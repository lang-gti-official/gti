#include "gti/frontend_shadow.h"

#include "gti/application_comparison.h"
#include "gti/frontend.h"
#include "gti/instance_identities.h"
#include "gti/lexer.h"

#include <algorithm>

namespace lang::frontend_shadow {
namespace {

// Admission filter only. Parsing and all meaning still belong to Frontend.
// No imports, directives, defaults, implicit dispatch or code generation.
bool scalarSource(const std::string &source) {
  Lexer lexer;
  const auto tokens = lexer.scan(source);
  if (lexer.hadError())
    return false;
  std::size_t i = 0;
  const auto take = [&](std::string_view spelling) {
    if (i == tokens.size() || tokens[i].lexeme != spelling)
      return false;
    ++i;
    return true;
  };
  const auto identifier = [&] {
    if (i == tokens.size() || tokens[i].kind != TokenKind::IDENTIFIER)
      return false;
    ++i;
    return true;
  };
  while (i < tokens.size() && tokens[i].kind != TokenKind::END_OF_FILE) {
    if (!take("int") || !identifier() || !take("("))
      return false;
    if (!take(")")) {
      do {
        if (!take("int") || !identifier())
          return false;
      } while (take(","));
      if (!take(")"))
        return false;
    }
    if (!take("{") || !take("return"))
      return false;
    while (!take(";")) {
      if (identifier() || take("(") || take(")") || take(",") || take("+") ||
          take("-") || take("*") || take("/") || take("%"))
        continue;
      if (i == tokens.size() || tokens[i].kind != TokenKind::INT_LITERAL)
        return false;
      ++i;
    }
    if (!take("}"))
      return false;
  }
  return i + 1 == tokens.size();
}

bool sameOutput(const Record &before, const Record &after) {
  const auto &a = before.summary;
  const auto &b = after.summary;
  return before.identity == after.identity && a.contract == b.contract &&
         sameApplicationFacts(a, b, a.contract == "entry") &&
         a.mayRaiseDefinedFailure == b.mayRaiseDefinedFailure &&
         a.storage == b.storage && a.retention == b.retention;
}

} // namespace

std::optional<Revision> analyze(Profile profile,
                                const std::filesystem::path &path,
                                const std::string &source) {
  if (!scalarSource(source))
    return std::nullopt;
  Revision revision{
      profile, std::filesystem::absolute(path).lexically_normal(), {}, {}};
  FrontendOptions options;
  if (profile == Profile::Editor) {
    options.lowerEntryUnitOnly = true;
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
  } else {
    options.requireEntryPoint = true;
    options.requireFunctionDefinitions = true;
  }
  auto parsing = options;
  parsing.stopAfter = FrontendPhase::Parsing;
  auto parsed = Frontend(parsing).analyze(revision.path, source);
  if (!parsed.syntaxValid || !parsed.sourceValid ||
      !parsed.diagnostics.empty() ||
      parsed.sourceGraph.sourceUnits().size() != 1)
    return std::nullopt;
  std::size_t cursor = 0;
  for (const auto &statement : parsed.program.declarations()) {
    const auto *function = stmtAs<FunctionDecl>(statement.get());
    if (!function || !separateApplicationBody(*function) ||
        !validApplicationExtent(*function, revision.path.string(), source,
                                cursor))
      return std::nullopt;
    const auto &extent = *function->body()->extent();
    revision.outline.push_back(source.substr(cursor, extent.start - cursor));
    cursor = extent.end;
    auto [it, unique] = revision.functions.try_emplace(function->name().lexeme);
    if (!unique)
      return std::nullopt;
    it->second.body = source.substr(extent.start, extent.end - extent.start);
  }
  revision.outline.push_back(source.substr(cursor));

  auto result =
      Frontend(options).analyzeParsed(revision.path, std::move(parsed));
  const auto &functions = result.hir.functionInstances();
  if (!result.canGenerateCode() || result.cancelled ||
      result.hadSuppressedDiagnostics || !result.diagnostics.empty() ||
      functions.empty() || functions.size() != revision.functions.size())
    return std::nullopt;
  const auto ids = persistentInstanceIdentities(result.semantics, result.hir);
  const auto bodies = applicationBodies(result.semantics, result.sourceGraph,
                                        result.hir, result.mir);
  std::set<std::string> seen;
  for (const auto &function : functions) {
    const auto found = bodies.functions.find(function.id);
    if (!function.source || found == bodies.functions.end() ||
        found->second.contract.empty())
      return std::nullopt;
    auto row = revision.functions.find(function.source->name().lexeme);
    if (row == revision.functions.end() || !row->second.identity.empty())
      return std::nullopt;
    auto &record = row->second;
    record.identity = ids.functions.at(function.id - 1);
    if (record.identity.empty() || !seen.insert(record.identity).second)
      return std::nullopt;
    record.summary = found->second;
    for (const auto &value : function.body.values) {
      if (value.kind == HirValueKind::Call) {
        if (!value.functionTarget || value.dispatch != CallDispatch::Static ||
            value.receiver || value.tracksCaller)
          return std::nullopt;
        const auto *target = functions.at(*value.functionTarget - 1).source;
        if (!target || target->name().lexeme == "main")
          return std::nullopt;
        record.demands.push_back(target->name().lexeme);
      } else if (value.functionTarget || value.functionPointerFunctionTarget)
        return std::nullopt;
    }
  }
  return revision;
}

namespace {

// A changed body always runs. Rediscover its edges before settling callers,
// including any newly formed cycles. Unchanged bodies replay only old edges.
// The oracle independently schedules the complete fresh graph.
std::vector<std::string> order(const Revision &previous, const Revision &fresh,
                               bool oracle) {
  std::map<std::string, std::vector<std::string>> callers;
  std::map<std::string, std::size_t> pending;
  std::vector<std::string> ready;
  for (const auto &[name, input] : fresh.functions) {
    const auto &old = previous.functions.at(name);
    const auto &edges =
        oracle || old.body != input.body ? input.demands : old.demands;
    pending[name] = edges.size();
    if (edges.empty())
      ready.push_back(name);
    for (const auto &target : edges)
      callers[target].push_back(name);
  }
  for (std::size_t i = 0; i < ready.size(); ++i)
    for (const auto &caller : callers[ready[i]])
      if (--pending[caller] == 0)
        ready.push_back(caller);
  return ready;
}

bool complete(const Revision &revision) {
  for (const auto &[name, row] : revision.functions) {
    if (row.identity.empty() || row.summary.contract.empty())
      return false;
    for (const auto &target : row.demands)
      if (!revision.functions.contains(target))
        return false;
  }
  return true;
}

} // namespace

Report compare(const Revision *previous, const Revision &fresh) {
  Report report;
  const bool cold = !previous || !complete(*previous);
  const bool compatible =
      !cold && previous->path == fresh.path &&
      previous->profile == fresh.profile &&
      previous->outline == fresh.outline &&
      previous->functions.size() == fresh.functions.size() &&
      std::ranges::all_of(fresh.functions, [&](const auto &row) {
        return previous->functions.contains(row.first);
      });
  for (const auto &[name, row] : fresh.functions)
    report.decisions[name] = cold         ? Decision::Cold
                             : compatible ? Decision::Cycle
                                          : Decision::Interface;
  if (!compatible)
    return report;

  std::map<std::string, const Record *> settled;
  for (const auto &name : order(*previous, fresh, false)) {
    const auto &old = previous->functions.at(name);
    const auto &current = fresh.functions.at(name);
    auto &decision = report.decisions.at(name);
    if (old.body != current.body) {
      decision = Decision::Body;
    } else {
      decision = Decision::Hit;
      for (const auto &target : old.demands)
        if (!sameOutput(previous->functions.at(target), *settled.at(target))) {
          decision = Decision::Dependency;
          break;
        }
    }
    if (decision == Decision::Hit) {
      report.replayed[name] = old.demands;
      settled[name] = &old;
    } else {
      settled[name] = &current;
    }
  }

  // Only now inspect the fresh outputs of predicted hits. Check each
  // invalidation against current edges and fully recomputed summaries.
  auto unresolved = settled;
  for (const auto &name : order(*previous, fresh, true)) {
    unresolved.erase(name);
    const auto &current = fresh.functions.at(name);
    const auto &old = previous->functions.at(name);
    const bool changed =
        std::ranges::any_of(current.demands, [&](const auto &target) {
          return !sameOutput(previous->functions.at(target),
                             fresh.functions.at(target));
        });
    const auto expected = old.body != current.body ? Decision::Body
                          : changed                ? Decision::Dependency
                                                   : Decision::Hit;
    if (report.decisions.at(name) != expected ||
        (expected == Decision::Hit &&
         (!sameOutput(old, current) ||
          report.replayed.at(name) != current.demands)))
      report.mismatches.insert(name);
  }
  for (const auto &[name, row] : unresolved)
    report.mismatches.insert(name);
  return report;
}
} // namespace lang::frontend_shadow
