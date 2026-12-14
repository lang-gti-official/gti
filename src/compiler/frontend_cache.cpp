#include "gti/frontend_cache.h"
#include "application_body_cache.h"
#include "gti/staged_dependency_cache.h"

#include <algorithm>
#include <functional>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <variant>

namespace lang {
namespace {

void combineHash(std::size_t &seed, std::size_t value) {
  seed ^= value + 0x9e3779b9U + (seed << 6U) + (seed >> 2U);
}

struct UnitKeyHash {
  std::size_t operator()(const FrontendUnitCacheKey &key) const {
    std::size_t result = std::hash<std::string>{}(key.canonicalPath);
    combineHash(result, std::hash<std::uint64_t>{}(key.sourceGeneration));
    combineHash(result, std::hash<std::uint64_t>{}(key.sourceDigest));
    combineHash(result, std::hash<std::uint64_t>{}(key.syntaxDigest));
    combineHash(result, std::hash<std::uint64_t>{}(key.dependencyDigest));
    combineHash(result, std::hash<std::string>{}(key.context));
    combineHash(result, key.completionOffset
                            ? std::hash<std::size_t>{}(*key.completionOffset)
                            : 0x51f15eU);
    return result;
  }
};

std::size_t tokenBytes(const std::vector<Token> &tokens) {
  std::size_t result = tokens.size() * sizeof(Token);
  for (const Token &token : tokens) {
    result += token.lexeme.size() + token.source.text().size();
    if (const auto *text = std::get_if<std::string>(&token.literal)) {
      result += text->size();
    }
    if (token.leadingDocumentationMarkdown) {
      result += token.leadingDocumentationMarkdown->size();
    }
  }
  return result;
}

std::size_t diagnosticBytes(const std::vector<Diagnostic> &diagnostics) {
  std::size_t result = diagnostics.size() * sizeof(Diagnostic);
  for (const Diagnostic &diagnostic : diagnostics) {
    result += diagnostic.code.size() + diagnostic.group.size() +
              diagnostic.message.size() + diagnostic.primary.source.size();
    result += diagnostic.related.size() * sizeof(RelatedDiagnostic);
    for (const RelatedDiagnostic &related : diagnostic.related) {
      result += related.span.source.size() + related.message.size();
    }
    result += diagnostic.fixes.size() * sizeof(FixIt);
    for (const FixIt &fix : diagnostic.fixes) {
      result +=
          fix.span.source.size() + fix.replacement.size() + fix.message.size();
    }
    result += diagnostic.hints.size() * sizeof(std::string);
    for (const std::string &hint : diagnostic.hints) {
      result += hint.size();
    }
    result += diagnostic.tags.size() * sizeof(DiagnosticTag);
  }
  return result;
}

std::size_t processedBytes(const ProcessedSourceUnit &processed) {
  std::size_t result =
      sizeof(ProcessedSourceUnit) + tokenBytes(*processed.tokens);
  for (const ProcessedSourceUnit::Directive &directive : processed.directives) {
    result += sizeof(directive) + tokenBytes(directive.tokens);
  }
  return result;
}

std::size_t keyBytes(const FrontendUnitCacheKey &key) {
  return sizeof(FrontendUnitCacheKey) + key.canonicalPath.size() +
         key.context.size();
}

} // namespace

class FrontendCache::Impl final {
public:
  explicit Impl(FrontendCacheLimits limits) : limits(limits) {}

  struct LexEntry {
    FrontendUnitCacheKey key;
    CachedLexedSource value;
    std::size_t estimatedBytes = 0;
    std::uint64_t lastUse = 0;
  };

  struct ParseEntry {
    FrontendUnitCacheKey key;
    CachedParsedUnit value;
    std::vector<std::weak_ptr<Stmt>> live;
    std::optional<std::weak_ptr<const LifetimeNames>> names;
    std::size_t estimatedBytes = 0;
    std::uint64_t lastUse = 0;
  };

  void eraseLex(std::list<LexEntry>::iterator entry) {
    estimatedBytes -= entry->estimatedBytes;
    lexIndex.erase(entry->key);
    lexEntries.erase(entry);
  }

  void eraseParse(std::list<ParseEntry>::iterator entry) {
    estimatedBytes -= entry->estimatedBytes;
    parseIndex.erase(entry->key);
    parseEntries.erase(entry);
  }

  std::size_t entries() const {
    return lexEntries.size() + parseEntries.size() + (application ? 1 : 0);
  }

  void dropApplication() {
    if (application)
      estimatedBytes -= application->estimatedBytes;
    application.reset();
  }

  // Dropping the last cache-owned reference need not lose the identity
  // of trees held by a live snapshot or semantic preamble. On byte
  // pressure give a shared, clean parse one more turn in the same LRU,
  // charging its handles. Never displace another row to exceed the count.
  bool releaseTrees() {
    auto &row = parseEntries.front();
    const auto &parsed = row.value;
    if (parsed.declarations.empty() || parsed.hadError ||
        !parsed.diagnostics.empty() || parsed.completionContext ||
        std::ranges::any_of(parsed.declarations, [](const auto &stmt) {
          return stmt.use_count() <= 1;
        }))
      return false;
    row.live.assign(parsed.declarations.begin(), parsed.declarations.end());
    if (parsed.lifetimeNames)
      row.names = parsed.lifetimeNames;
    row.value = {};
    estimatedBytes -= row.estimatedBytes;
    row.estimatedBytes = sizeof(ParseEntry) + keyBytes(row.key) +
                         row.live.capacity() * sizeof(std::weak_ptr<Stmt>);
    estimatedBytes += row.estimatedBytes;
    row.lastUse = ++clock;
    parseEntries.splice(parseEntries.end(), parseEntries, parseEntries.begin());
    return true;
  }

  void evict() {
    while (entries() > limits.maximumEntries ||
           estimatedBytes > limits.maximumEstimatedBytes) {
      if (application &&
          (lexEntries.empty() || applicationUse < lexEntries.front().lastUse) &&
          (parseEntries.empty() ||
           applicationUse < parseEntries.front().lastUse)) {
        dropApplication();
        continue;
      }
      const bool evictLex =
          parseEntries.empty() ||
          (!lexEntries.empty() &&
           lexEntries.front().lastUse <= parseEntries.front().lastUse);
      if (evictLex) {
        eraseLex(lexEntries.begin());
      } else if (entries() > limits.maximumEntries || !releaseTrees()) {
        eraseParse(parseEntries.begin());
      }
    }
  }

  std::shared_ptr<const ApplicationGeneration> application;
  std::uint64_t applicationUse = 0;
  std::uint64_t applicationTicket = 0;
  FrontendCacheLimits limits;
  mutable std::mutex mutex;
  std::uint64_t clock = 0;
  std::size_t estimatedBytes = 0;
  std::list<LexEntry> lexEntries;
  std::list<ParseEntry> parseEntries;
  std::unordered_map<FrontendUnitCacheKey, std::list<LexEntry>::iterator,
                     UnitKeyHash>
      lexIndex;
  std::unordered_map<FrontendUnitCacheKey, std::list<ParseEntry>::iterator,
                     UnitKeyHash>
      parseIndex;
};

FrontendCache::FrontendCache(FrontendCacheLimits limits)
    : impl(std::make_unique<Impl>(limits)) {}

FrontendCache::~FrontendCache() = default;

ApplicationBodyRequest::ApplicationBodyRequest(FrontendCache &owner,
                                               std::string context)
    : cache(owner) {
  pending.context = std::move(context);
  pending.estimatedBytes = sizeof(pending) + pending.context.capacity();
  auto &impl = *cache.impl;
  std::lock_guard lock(impl.mutex);
  ticket = ++impl.applicationTicket;
  if (impl.application && impl.application->context == pending.context) {
    previous = impl.application;
    impl.applicationUse = ++impl.clock;
  }
}

const ApplicationAnswer *
ApplicationBodyRequest::lookup(const std::string &key) const {
  if (!previous)
    return nullptr;
  const auto found = previous->answers.find(key);
  return found == previous->answers.end() ? nullptr : &found->second;
}

void ApplicationBodyRequest::stage(std::string key, ApplicationAnswer answer) {
  if (pending.answers.size() >= 256)
    return;
  const auto bytes = sizeof(decltype(pending.answers)::value_type) +
                     4 * sizeof(void *) + key.capacity() +
                     sizeof(ApplicationExpression) * answer.capacity();
  if (pending.estimatedBytes + bytes <=
          cache.impl->limits.maximumEstimatedBytes &&
      pending.answers.try_emplace(std::move(key), std::move(answer)).second)
    pending.estimatedBytes += bytes;
}

// The checked imports have no visibility of the entry. The preamble
// identity is process-local, changes on dependency or configuration edits,
// and is never shared with a new parse of the same source.
void ApplicationBodyRequest::prepareMacros(const SourceGraph &graph,
                                           std::uint64_t preamble) {
  std::vector<bool> fixed(graph.sourceUnits().size() + 1, false);
  for (const auto &unit : graph.sourceUnits())
    fixed[unit.id] = !unit.entry;
  macros = std::make_shared<StagedDependencyCache>();
  macros->prepare(std::to_string(preamble), std::move(fixed),
                  previous ? std::string_view(previous->expansions)
                           : std::string_view{});
}

void ApplicationBodyRequest::publish() {
  if (macros) {
    pending.expansions = macros->snapshot();
    pending.estimatedBytes += pending.expansions.capacity();
  }
  if (pending.answers.empty() && pending.expansions.empty())
    return;
  auto &impl = *cache.impl;
  std::lock_guard lock(impl.mutex);
  if (ticket != impl.applicationTicket)
    return;
  impl.dropApplication();
  impl.application =
      std::make_shared<const ApplicationGeneration>(std::move(pending));
  impl.estimatedBytes += impl.application->estimatedBytes;
  impl.applicationUse = ++impl.clock;
  impl.evict();
}

std::optional<CachedLexedSource>
FrontendCache::lookupLexed(const FrontendUnitCacheKey &key,
                           std::optional<std::string_view> exactSource) {
  if (key.sourceDigest == 0) {
    return std::nullopt;
  }
  const std::lock_guard lock(impl->mutex);
  const auto found = impl->lexIndex.find(key);
  if (found == impl->lexIndex.end() ||
      (exactSource && found->second->value.source != *exactSource)) {
    return std::nullopt;
  }
  found->second->lastUse = ++impl->clock;
  impl->lexEntries.splice(impl->lexEntries.end(), impl->lexEntries,
                          found->second);
  return found->second->value;
}

void FrontendCache::storeLexed(FrontendUnitCacheKey key,
                               CachedLexedSource source) {
  if (key.sourceDigest == 0 || source.sourceDigest != key.sourceDigest) {
    return;
  }
  const std::lock_guard lock(impl->mutex);
  if (const auto found = impl->lexIndex.find(key);
      found != impl->lexIndex.end()) {
    impl->eraseLex(found->second);
  }
  const std::size_t bytes =
      sizeof(Impl::LexEntry) + keyBytes(key) + source.source.size() +
      (source.tokens ? tokenBytes(*source.tokens) : 0) +
      (source.processed ? processedBytes(*source.processed) : 0) +
      diagnosticBytes(source.diagnostics);
  impl->lexEntries.push_back({.key = std::move(key),
                              .value = std::move(source),
                              .estimatedBytes = bytes,
                              .lastUse = ++impl->clock});
  auto inserted = std::prev(impl->lexEntries.end());
  impl->estimatedBytes += bytes;
  impl->lexIndex.emplace(inserted->key, inserted);
  impl->evict();
}

void FrontendCache::storeProcessed(
    const FrontendUnitCacheKey &key, std::string_view source,
    std::shared_ptr<const ProcessedSourceUnit> processed) {
  if (key.sourceDigest == 0 || processed == nullptr) {
    return;
  }
  const std::lock_guard lock(impl->mutex);
  const auto found = impl->lexIndex.find(key);
  if (found == impl->lexIndex.end() || found->second->value.source != source) {
    return;
  }
  Impl::LexEntry &entry = *found->second;
  const std::size_t previous =
      (entry.value.tokens ? tokenBytes(*entry.value.tokens) : 0) +
      (entry.value.processed ? processedBytes(*entry.value.processed) : 0);
  const std::size_t replacement = processedBytes(*processed);
  entry.value.tokens.reset();
  entry.value.processed = std::move(processed);
  entry.estimatedBytes = entry.estimatedBytes - previous + replacement;
  impl->estimatedBytes = impl->estimatedBytes - previous + replacement;
  impl->evict();
}

std::optional<CachedParsedUnit>
FrontendCache::lookupParsed(const FrontendUnitCacheKey &key) {
  if (key.sourceDigest == 0 || key.syntaxDigest == 0 ||
      key.dependencyDigest == 0) {
    return std::nullopt;
  }
  const std::lock_guard lock(impl->mutex);
  const auto found = impl->parseIndex.find(key);
  if (found == impl->parseIndex.end()) {
    return std::nullopt;
  }
  found->second->lastUse = ++impl->clock;
  impl->parseEntries.splice(impl->parseEntries.end(), impl->parseEntries,
                            found->second);
  const auto &row = *found->second;
  if (row.live.empty())
    return row.value;

  // Require the entire original unit. Do not resurrect a partial tree
  // or silently omit lifetime syntax if another worker just released it.
  CachedParsedUnit result;
  if (row.names && !(result.lifetimeNames = row.names->lock())) {
    impl->eraseParse(found->second);
    return std::nullopt;
  }
  result.declarations.reserve(row.live.size());
  for (const auto &ref : row.live) {
    auto stmt = ref.lock();
    if (!stmt) {
      impl->eraseParse(found->second);
      return std::nullopt;
    }
    result.declarations.push_back(std::move(stmt));
  }
  return result;
}

void FrontendCache::storeParsed(FrontendUnitCacheKey key,
                                std::size_t estimatedInputBytes,
                                CachedParsedUnit parsed) {
  if (key.sourceDigest == 0 || key.syntaxDigest == 0 ||
      key.dependencyDigest == 0) {
    return;
  }
  const std::lock_guard lock(impl->mutex);
  if (const auto found = impl->parseIndex.find(key);
      found != impl->parseIndex.end()) {
    impl->eraseParse(found->second);
  }
  // AST nodes own nested trees whose allocator size is not directly exposed.
  // Charge four times the exact processed-token footprint plus declaration
  // handles; this deliberately overestimates small units for predictable LRU
  // pressure rather than pretending the cache has byte-perfect accounting.
  const std::size_t bytes = sizeof(Impl::ParseEntry) + keyBytes(key) +
                            estimatedInputBytes * 4U +
                            parsed.declarations.size() * sizeof(StmtPtr) +
                            diagnosticBytes(parsed.diagnostics);
  impl->parseEntries.push_back({.key = std::move(key),
                                .value = std::move(parsed),
                                .estimatedBytes = bytes,
                                .lastUse = ++impl->clock});
  auto inserted = std::prev(impl->parseEntries.end());
  impl->estimatedBytes += bytes;
  impl->parseIndex.emplace(inserted->key, inserted);
  impl->evict();
}

void FrontendCache::invalidate(std::string_view canonicalPath) {
  const std::lock_guard lock(impl->mutex);
  ++impl->applicationTicket;
  impl->dropApplication();
  for (auto entry = impl->lexEntries.begin();
       entry != impl->lexEntries.end();) {
    if (entry->key.canonicalPath == canonicalPath) {
      auto current = entry++;
      impl->eraseLex(current);
    } else {
      ++entry;
    }
  }
  for (auto entry = impl->parseEntries.begin();
       entry != impl->parseEntries.end();) {
    if (entry->key.canonicalPath == canonicalPath) {
      auto current = entry++;
      impl->eraseParse(current);
    } else {
      ++entry;
    }
  }
}

FrontendCacheStats FrontendCache::stats() const {
  const std::lock_guard lock(impl->mutex);
  return {.entries = impl->entries(),
          .estimatedBytes = impl->estimatedBytes,
          .limits = impl->limits};
}

} // namespace lang
