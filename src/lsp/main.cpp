#include "../driver/procedural_worker.h"
#include "gti/driver/compilation.h"
#include "gti/driver/declaration_generation.h"
#include "gti/driver/project_facts.h"
#include "gti/format_config.h"
#include "gti/formatter.h"
#include "gti/frontend.h"
#include "gti/language_queries.h"
#include "gti/lexer.h"
#include "gti/module_name.h"
#include "gti/region_check.h"
#include "gti/standard_library.h"
#include "gti/support.h"
#include "gti/token.h"
#include "gti/token_classification.h"

#include "analysis_budget.h"
#include "frontend_snapshot_state.h"

#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/thread.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using JsonArray = llvm::json::Array;
using JsonObject = llvm::json::Object;
using JsonValue = llvm::json::Value;

using SteadyClock = std::chrono::steady_clock;

// Darwin's default secondary-thread stack is too small for the recursive
// frontend in an unoptimized build: native exhaustion can otherwise precede
// the compiler's structured 64-level parser diagnostic. Keep the frontend
// workers long-lived, but give every compiler-facing worker the same practical
// stack budget as an ordinary compiler process.
constexpr unsigned frontendWorkerStackSize = 8U * 1024U * 1024U;

// Every open document is its own whole-program root, so one shared-dependency
// edit queues an independent analysis per open dependant. A small pool runs
// them concurrently. Each in-flight analysis holds a complete frontend result,
// which is why the default stays well below the host's core count.
constexpr unsigned maximumDefaultAnalysisWorkers = 4;
constexpr unsigned maximumAnalysisWorkers = 16;

unsigned analysisWorkerCountFromEnvironment() {
  if (const char *configured = std::getenv("GTI_LSP_ANALYSIS_WORKERS");
      configured != nullptr && *configured != '\0') {
    const char *end = configured + std::strlen(configured);
    unsigned value = 0;
    const auto [last, error] = std::from_chars(configured, end, value);
    if (error == std::errc{} && last == end && value >= 1 &&
        value <= maximumAnalysisWorkers) {
      return value;
    }
  }
  return std::clamp(std::thread::hardware_concurrency() / 2, 1U,
                    maximumDefaultAnalysisWorkers);
}

// An edit does not start its analysis at once. The scheduler waits for a
// short, adaptive period so a burst of keystrokes collapses into one
// whole-program analysis of the final text, as clangd's update debounce does.
// The wait is the document's median recent analysis time, bounded below so a
// trivially cheap file still coalesces and above so a slow file is never
// deferred for long: a further edit cancels a running analysis of the same
// document (`AnalysisRequest::cancellation`), so starting early wastes no
// waiting. A semantic request waiting on the document ends the wait
// immediately. `GTI_LSP_UPDATE_DEBOUNCE_MS` pins a fixed wait (0 disables it)
// for benchmarks and tests.
constexpr std::chrono::milliseconds minimumUpdateDebounce{50};
constexpr std::chrono::milliseconds maximumUpdateDebounce{150};
constexpr std::size_t analysisDurationHistory = 8;

// A raw-pointer audit of a published generation starts only after the document
// has been quiet for this long with nothing interactive pending, or at once on
// save. `GTI_LSP_AUDIT_QUIET_MS` pins it for tests.
constexpr std::chrono::milliseconds defaultAuditQuietPeriod{2000};

std::chrono::milliseconds auditQuietPeriodFromEnvironment() {
  if (const char *configured = std::getenv("GTI_LSP_AUDIT_QUIET_MS");
      configured != nullptr && *configured != '\0') {
    const char *end = configured + std::strlen(configured);
    unsigned value = 0;
    const auto [last, error] = std::from_chars(configured, end, value);
    if (error == std::errc{} && last == end && value <= 600000) {
      return std::chrono::milliseconds(value);
    }
  }
  return defaultAuditQuietPeriod;
}

std::optional<std::chrono::microseconds> fixedUpdateDebounceFromEnvironment() {
  if (const char *configured = std::getenv("GTI_LSP_UPDATE_DEBOUNCE_MS");
      configured != nullptr && *configured != '\0') {
    const char *end = configured + std::strlen(configured);
    unsigned value = 0;
    const auto [last, error] = std::from_chars(configured, end, value);
    if (error == std::errc{} && last == end && value <= 10000) {
      return std::chrono::milliseconds(value);
    }
  }
  return std::nullopt;
}

#if !defined(GTI_BUILD_STDLIB_ROOT)
#define GTI_BUILD_STDLIB_ROOT ""
#endif

#if !defined(GTI_VERSION)
#define GTI_VERSION "development"
#endif

struct Position {
  std::uint32_t line = 0;
  std::uint32_t character = 0;
};

struct LspRange {
  Position start;
  Position end;
};

struct SemanticToken {
  Position position;
  std::uint32_t length = 0;
  std::uint32_t type = 0;
  std::uint32_t modifiers = 0;

  bool operator==(const SemanticToken &other) const {
    return position.line == other.position.line &&
           position.character == other.position.character &&
           length == other.length && type == other.type &&
           modifiers == other.modifiers;
  }
};

std::optional<std::filesystem::path> frontendTracePathFromEnvironment() {
  const char *configured = std::getenv("GTI_LSP_FRONTEND_TRACE");
  if (configured == nullptr || *configured == '\0') {
    return std::nullopt;
  }
  return std::filesystem::path(configured);
}

JsonArray stringArray(const std::vector<std::string> &values) {
  JsonArray result;
  result.reserve(values.size());
  for (const std::string &value : values) {
    result.emplace_back(value);
  }
  return result;
}

enum SemanticTokenType : std::uint32_t {
  Keyword,
  Type,
  TypeParameter,
  Namespace,
  Class,
  Function,
  Method,
  Variable,
  Parameter,
  Property,
  String,
  Number,
  Operator,
  Macro,
  Decorator,
  Comment,
  EnumMember,
  Struct,
  Enum,
};

enum SemanticTokenModifier : std::uint32_t {
  Declaration = 1U << 0U,
  Definition = 1U << 1U,
  Readonly = 1U << 2U,
  DefaultLibrary = 1U << 3U,
  FunctionScope = 1U << 4U,
  Static = 1U << 5U,
  InactiveCode = 1U << 6U,
};

struct SemanticClassification {
  std::uint32_t type = Variable;
  std::uint32_t modifiers = 0;
};

struct LspRelatedDiagnostic {
  lang::RelatedDiagnostic related;
  std::string uri;
  std::shared_ptr<const std::string> source;
  LspRange range;
};

struct LspFixIt {
  lang::FixIt fix;
  std::string uri;
  std::shared_ptr<const std::string> source;
  LspRange range;
  bool sourceKnown = false;
};

struct RepairInputs {
  std::unordered_map<std::string, std::uint64_t> dependencies;
  std::unordered_map<std::string, std::uint64_t> documentGenerations;
  lang::lsp::FrontendSourceSnapshot sources;
};

struct LspDiagnostic {
  lang::Diagnostic diagnostic;
  std::string uri;
  std::shared_ptr<const std::string> source;
  LspRange range;
  std::vector<LspRelatedDiagnostic> related;
  std::vector<LspFixIt> fixes;
  std::string repairSnapshot;
  std::shared_ptr<const RepairInputs> earlyRepairInputs;
  bool provisionalLookup = false;
  bool primaryError = false;
};

// Bind only diagnostics proved by this publication. A retained diagnostic
// alongside them may come from a different edit or a different set of inputs.
void bindEarlyRepairs(
    std::span<LspDiagnostic> diagnostics, const std::string &uri,
    std::uint64_t generation,
    const std::unordered_map<std::string, std::uint64_t> &dependencies,
    const std::unordered_map<std::string, std::uint64_t> &documentGenerations,
    const lang::lsp::FrontendSourceSnapshot &sources) {
  std::shared_ptr<const RepairInputs> inputs;
  for (auto &diagnostic : diagnostics) {
    if (diagnostic.uri != uri || diagnostic.fixes.empty())
      continue;
    if (!inputs)
      inputs = std::make_shared<const RepairInputs>(
          RepairInputs{dependencies, documentGenerations, sources});
    diagnostic.repairSnapshot = uri + ":" + std::to_string(generation);
    diagnostic.earlyRepairInputs = inputs;
  }
}

struct CodeActionCandidate {
  LspDiagnostic diagnostic;
  std::vector<LspFixIt> fixes;
  std::optional<std::int64_t> version;
  bool preferred = false;
};

std::string repairIdentity(const LspFixIt &fix, std::size_t index) {
  return fix.fix.repairId.empty() ? "singleton:" + std::to_string(index)
                                  : "group:" + fix.fix.repairId;
}

std::string_view applicabilityName(lang::RepairApplicability applicability) {
  switch (applicability) {
  case lang::RepairApplicability::MachineApplicable:
    return "machineApplicable";
  case lang::RepairApplicability::RequiresReview:
    return "requiresReview";
  case lang::RepairApplicability::Incomplete:
    return "incomplete";
  }
  return "incomplete";
}

// This first profile is single-document and all-or-nothing. Source equality
// and versions are checked again against live overlays before emitting edits.
bool validRepairGroup(const std::vector<LspFixIt> &fixes) {
  if (fixes.empty())
    return false;
  const auto boundary = [](std::string_view text, std::size_t offset) {
    return offset <= text.size() &&
           (offset == text.size() ||
            (static_cast<unsigned char>(text[offset]) & 0xc0U) != 0x80U) &&
           !(offset > 0 && offset < text.size() && text[offset - 1] == '\r' &&
             text[offset] == '\n');
  };
  for (std::size_t i = 0; i < fixes.size(); ++i) {
    const auto &edit = fixes[i];
    const auto &span = edit.fix.span;
    if (!edit.sourceKnown || edit.uri != fixes.front().uri ||
        (edit.source != fixes.front().source &&
         *edit.source != *fixes.front().source) ||
        edit.fix.applicability == lang::RepairApplicability::Incomplete ||
        edit.fix.applicability != fixes.front().fix.applicability ||
        span.start > span.end || !boundary(*edit.source, span.start) ||
        !boundary(*edit.source, span.end) ||
        std::string_view(*edit.source)
                .substr(span.start, span.end - span.start) ==
            edit.fix.replacement)
      return false;
    for (std::size_t j = 0; j < i; ++j) {
      const auto &other = fixes[j].fix.span;
      // Also reject insertions touching another edit: their ordering would
      // otherwise be client-dependent, including two insertions at one byte.
      if ((span.start < other.end && other.start < span.end) ||
          (span.start == span.end && span.start >= other.start &&
           span.start <= other.end) ||
          (other.start == other.end && other.start >= span.start &&
           other.start <= span.end))
        return false;
    }
  }
  return true;
}

std::vector<std::vector<LspFixIt>>
repairGroups(const LspDiagnostic &diagnostic) {
  std::vector<std::vector<LspFixIt>> groups;
  std::unordered_map<std::string, std::size_t> indexes;
  for (std::size_t i = 0; i < diagnostic.fixes.size(); ++i) {
    const auto &fix = diagnostic.fixes[i];
    const auto [entry, inserted] =
        indexes.emplace(repairIdentity(fix, i), groups.size());
    if (inserted)
      groups.emplace_back();
    groups[entry->second].push_back(fix);
  }
  return groups;
}

bool hasAvailableRepair(const LspDiagnostic &diagnostic) {
  const auto groups = repairGroups(diagnostic);
  return std::any_of(groups.begin(), groups.end(), validRepairGroup);
}

constexpr std::string_view diagnosticSource = "gti";
std::mutex outputMutex;

std::size_t utf8SequenceLength(unsigned char byte) {
  if ((byte & 0x80U) == 0) {
    return 1;
  }
  if ((byte & 0xE0U) == 0xC0U) {
    return 2;
  }
  if ((byte & 0xF0U) == 0xE0U) {
    return 3;
  }
  if ((byte & 0xF8U) == 0xF0U) {
    return 4;
  }
  return 1;
}

std::uint32_t utf16Length(std::string_view text) {
  std::uint32_t length = 0;
  for (std::size_t index = 0; index < text.size();) {
    const std::size_t sequenceLength =
        std::min(utf8SequenceLength(static_cast<unsigned char>(text[index])),
                 text.size() - index);
    length += sequenceLength == 4 ? 2 : 1;
    index += sequenceLength;
  }
  return length;
}

class SourcePositionIndex {
public:
  explicit SourcePositionIndex(std::string_view source) : source(source) {
    lineStarts.push_back(0);
    for (std::size_t index = 0; index < source.size(); ++index) {
      if (source[index] == '\n') {
        lineStarts.push_back(index + 1);
      }
    }
  }

  [[nodiscard]] Position at(std::size_t byteOffset) const {
    const std::size_t limit = std::min(byteOffset, source.size());
    const auto next =
        std::upper_bound(lineStarts.begin(), lineStarts.end(), limit);
    const std::size_t line =
        static_cast<std::size_t>(std::distance(lineStarts.begin(), next) - 1);
    return Position{.line = static_cast<std::uint32_t>(line),
                    .character = utf16Length(source.substr(
                        lineStarts[line], limit - lineStarts[line]))};
  }

  [[nodiscard]] std::optional<std::size_t> byteOffset(Position position) const {
    if (position.line >= lineStarts.size()) {
      return std::nullopt;
    }
    const std::size_t lineStart = lineStarts[position.line];
    std::size_t lineEnd = position.line + 1 < lineStarts.size()
                              ? lineStarts[position.line + 1] - 1
                              : source.size();
    if (lineEnd > lineStart && source[lineEnd - 1] == '\r') {
      --lineEnd;
    }

    std::uint32_t character = 0;
    for (std::size_t index = lineStart; index < lineEnd;) {
      if (character == position.character) {
        return index;
      }
      const std::size_t sequenceLength = std::min(
          utf8SequenceLength(static_cast<unsigned char>(source[index])),
          lineEnd - index);
      const std::uint32_t codeUnits = sequenceLength == 4 ? 2 : 1;
      if (position.character < character + codeUnits) {
        return std::nullopt;
      }
      character += codeUnits;
      index += sequenceLength;
    }
    return character == position.character ? std::optional<std::size_t>(lineEnd)
                                           : std::nullopt;
  }

private:
  std::string_view source;
  std::vector<std::size_t> lineStarts;
};

// The index borrows the exact editor bytes, including unexpanded macros.
struct IndexedEditorSource {
  explicit IndexedEditorSource(const std::string &source)
      : text(source), positions(text) {}
  IndexedEditorSource(const IndexedEditorSource &) = delete;
  IndexedEditorSource &operator=(const IndexedEditorSource &) = delete;

  const std::string text;
  const SourcePositionIndex positions;
};

JsonValue positionJson(Position position) {
  return JsonObject{{"line", position.line}, {"character", position.character}};
}

JsonValue rangeJson(const SourcePositionIndex &positions,
                    std::size_t byteOffset, std::size_t byteLength) {
  return JsonObject{
      {"start", positionJson(positions.at(byteOffset))},
      {"end", positionJson(positions.at(byteOffset + byteLength))}};
}

JsonValue rangeJson(std::string_view source, std::size_t byteOffset,
                    std::size_t byteLength) {
  return rangeJson(SourcePositionIndex(source), byteOffset, byteLength);
}

const JsonValue *member(const JsonValue *value, llvm::StringRef name) {
  const JsonObject *object = value != nullptr ? value->getAsObject() : nullptr;
  return object != nullptr ? object->get(name) : nullptr;
}

std::string stringMember(const JsonValue *object, llvm::StringRef name) {
  const JsonValue *value = member(object, name);
  const std::optional<llvm::StringRef> string =
      value != nullptr ? value->getAsString() : std::nullopt;
  return string ? string->str() : std::string{};
}

std::size_t sizeMember(const JsonValue *object, llvm::StringRef name,
                       std::size_t fallback) {
  const JsonValue *value = member(object, name);
  const std::optional<std::int64_t> number =
      value != nullptr ? value->getAsInteger() : std::nullopt;
  if (!number) {
    return fallback;
  }
  return *number > 0 ? static_cast<std::size_t>(*number) : fallback;
}

std::optional<std::int64_t> integerMember(const JsonValue *object,
                                          llvm::StringRef name) {
  const JsonValue *value = member(object, name);
  return value != nullptr ? value->getAsInteger() : std::nullopt;
}

std::optional<Position> positionMember(const JsonValue *object) {
  const std::optional<std::int64_t> line = integerMember(object, "line");
  const std::optional<std::int64_t> character =
      integerMember(object, "character");
  if (!line || !character || *line < 0 || *character < 0 ||
      *line > std::numeric_limits<std::uint32_t>::max() ||
      *character > std::numeric_limits<std::uint32_t>::max()) {
    return std::nullopt;
  }
  return Position{.line = static_cast<std::uint32_t>(*line),
                  .character = static_cast<std::uint32_t>(*character)};
}

std::optional<LspRange> rangeMember(const JsonValue *object) {
  const std::optional<Position> start = positionMember(member(object, "start"));
  const std::optional<Position> end = positionMember(member(object, "end"));
  if (!start || !end) {
    return std::nullopt;
  }
  return LspRange{.start = *start, .end = *end};
}

bool samePosition(Position left, Position right) {
  return left.line == right.line && left.character == right.character;
}

bool positionBefore(Position left, Position right) {
  return left.line < right.line ||
         (left.line == right.line && left.character < right.character);
}

bool validRange(const LspRange &range) {
  return !positionBefore(range.end, range.start);
}

bool rangesIntersect(const LspRange &left, const LspRange &right) {
  if (!validRange(left) || !validRange(right)) {
    return false;
  }
  if (samePosition(left.start, left.end)) {
    return !positionBefore(left.start, right.start) &&
           !positionBefore(right.end, left.start);
  }
  if (samePosition(right.start, right.end)) {
    return !positionBefore(right.start, left.start) &&
           !positionBefore(left.end, right.start);
  }
  return positionBefore(left.start, right.end) &&
         positionBefore(right.start, left.end);
}

bool boolMember(const JsonValue *object, llvm::StringRef name, bool fallback) {
  const JsonValue *value = member(object, name);
  const std::optional<bool> boolean =
      value != nullptr ? value->getAsBoolean() : std::nullopt;
  return boolean.value_or(fallback);
}

std::string requestIdKey(const JsonValue *id) {
  if (id == nullptr ||
      (!id->getAsInteger().has_value() && !id->getAsString().has_value())) {
    return {};
  }
  return llvm::formatv("{0}", *id).str();
}

bool formatListContains(const JsonValue *formatList, std::string_view format) {
  const JsonArray *formats =
      formatList != nullptr ? formatList->getAsArray() : nullptr;
  if (formats == nullptr) {
    return false;
  }
  for (const JsonValue &candidate : *formats) {
    const std::optional<llvm::StringRef> value = candidate.getAsString();
    if (value && llvm::StringRef(format.data(), format.size()) == *value) {
      return true;
    }
  }
  return false;
}

bool supportsHoverFormat(const JsonValue *params, std::string_view format) {
  return formatListContains(
      member(member(member(member(params, "capabilities"), "textDocument"),
                    "hover"),
             "contentFormat"),
      format);
}

bool supportsCompletionDocumentationMarkdown(const JsonValue *params) {
  return formatListContains(
      member(
          member(member(member(member(params, "capabilities"), "textDocument"),
                        "completion"),
                 "completionItem"),
          "documentationFormat"),
      "markdown");
}

bool supportsSignatureDocumentationMarkdown(const JsonValue *params) {
  return formatListContains(
      member(
          member(member(member(member(params, "capabilities"), "textDocument"),
                        "signatureHelp"),
                 "signatureInformation"),
          "documentationFormat"),
      "markdown");
}

bool supportsCompletionSnippets(const JsonValue *params) {
  const JsonValue *completionItem =
      member(member(member(member(params, "capabilities"), "textDocument"),
                    "completion"),
             "completionItem");
  return boolMember(completionItem, "snippetSupport", false);
}

bool supportsSemanticTokenRefresh(const JsonValue *params) {
  const JsonValue *semanticTokens = member(
      member(member(params, "capabilities"), "workspace"), "semanticTokens");
  return boolMember(semanticTokens, "refreshSupport", false);
}

bool supportsWorkspaceDocumentChanges(const JsonValue *params) {
  const JsonValue *workspaceEdit = member(
      member(member(params, "capabilities"), "workspace"), "workspaceEdit");
  return boolMember(workspaceEdit, "documentChanges", false);
}

bool supportsWatchedFilesDynamicRegistration(const JsonValue *params) {
  const JsonValue *watchedFiles =
      member(member(member(params, "capabilities"), "workspace"),
             "didChangeWatchedFiles");
  return boolMember(watchedFiles, "dynamicRegistration", false);
}

const JsonValue *publishDiagnosticsCapabilities(const JsonValue *params) {
  return member(member(member(params, "capabilities"), "textDocument"),
                "publishDiagnostics");
}

bool supportsDiagnosticRelatedInformation(const JsonValue *params) {
  return boolMember(publishDiagnosticsCapabilities(params),
                    "relatedInformation", false);
}

bool supportsDiagnosticData(const JsonValue *params) {
  return boolMember(publishDiagnosticsCapabilities(params), "dataSupport",
                    false);
}

bool supportsDiagnosticTag(const JsonValue *params, lang::DiagnosticTag tag) {
  const JsonValue *valueSet = member(
      member(publishDiagnosticsCapabilities(params), "tagSupport"), "valueSet");
  const JsonArray *values =
      valueSet == nullptr ? nullptr : valueSet->getAsArray();
  if (values == nullptr) {
    return false;
  }
  const std::int64_t expected = static_cast<std::int64_t>(tag);
  return std::any_of(values->begin(), values->end(),
                     [expected](const JsonValue &value) {
                       return value.getAsInteger() == expected;
                     });
}

const JsonValue *codeActionCapabilities(const JsonValue *params) {
  return member(member(member(params, "capabilities"), "textDocument"),
                "codeAction");
}

bool supportsCodeActionLiterals(const JsonValue *params) {
  const JsonValue *literalSupport =
      member(codeActionCapabilities(params), "codeActionLiteralSupport");
  const JsonValue *valueSet =
      member(member(literalSupport, "codeActionKind"), "valueSet");
  return literalSupport != nullptr &&
         literalSupport->getAsObject() != nullptr && valueSet != nullptr &&
         valueSet->getAsArray() != nullptr;
}

bool supportsPreferredCodeActions(const JsonValue *params) {
  return boolMember(codeActionCapabilities(params), "isPreferredSupport",
                    false);
}

bool supportsHierarchicalDocumentSymbols(const JsonValue *params) {
  const JsonValue *documentSymbol = member(
      member(member(params, "capabilities"), "textDocument"), "documentSymbol");
  return boolMember(documentSymbol, "hierarchicalDocumentSymbolSupport", false);
}

bool contextAllowsQuickFix(const JsonValue *context) {
  const JsonValue *only = member(context, "only");
  const JsonArray *kinds = only != nullptr ? only->getAsArray() : nullptr;
  if (kinds == nullptr) {
    return true;
  }
  for (const JsonValue &kind : *kinds) {
    const std::optional<llvm::StringRef> name = kind.getAsString();
    if (name && *name == "quickfix") {
      return true;
    }
  }
  return false;
}

void sendJson(JsonValue message) {
  const std::lock_guard lock(outputMutex);
  const std::string json = llvm::formatv("{0}", message).str();
  std::cout << "Content-Length: " << json.size() << "\r\n\r\n";
  std::cout.write(json.data(), static_cast<std::streamsize>(json.size()));
  std::cout.flush();
}

std::optional<std::string> readMessage() {
  constexpr std::size_t maxContentLength = 16U * 1024U * 1024U;
  std::string header;
  std::size_t contentLength = 0;
  bool hasContentLength = false;

  while (std::getline(std::cin, header)) {
    if (!header.empty() && header.back() == '\r') {
      header.pop_back();
    }
    if (header.empty()) {
      break;
    }

    const std::size_t colon = header.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    std::string name = header.substr(0, colon);
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char value) {
                     return static_cast<char>(std::tolower(value));
                   });
    if (name == "content-length") {
      std::string_view value(header);
      value.remove_prefix(colon + 1);
      while (!value.empty() &&
             std::isspace(static_cast<unsigned char>(value.front())) != 0) {
        value.remove_prefix(1);
      }
      while (!value.empty() &&
             std::isspace(static_cast<unsigned char>(value.back())) != 0) {
        value.remove_suffix(1);
      }
      std::size_t parsed = 0;
      const auto [end, error] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (hasContentLength || value.empty() || error != std::errc{} ||
          end != value.data() + value.size() || parsed > maxContentLength) {
        return std::nullopt;
      }
      contentLength = parsed;
      hasContentLength = true;
    }
  }

  if (!hasContentLength) {
    return std::nullopt;
  }

  std::string payload(contentLength, '\0');
  std::cin.read(payload.data(), static_cast<std::streamsize>(contentLength));
  if (static_cast<std::size_t>(std::cin.gcount()) != contentLength) {
    return std::nullopt;
  }
  return payload;
}

JsonValue response(const JsonValue *id, JsonValue result) {
  return JsonObject{{"jsonrpc", "2.0"},
                    {"id", id != nullptr ? JsonValue(*id) : JsonValue(nullptr)},
                    {"result", std::move(result)}};
}

JsonValue response(const JsonValue &id, JsonValue result) {
  return response(&id, std::move(result));
}

JsonValue errorResponse(const JsonValue *id, int code,
                        std::string_view message) {
  return JsonObject{
      {"jsonrpc", "2.0"},
      {"id", id != nullptr ? JsonValue(*id) : JsonValue(nullptr)},
      {"error", JsonObject{{"code", code}, {"message", std::string(message)}}}};
}

JsonValue errorResponse(const JsonValue &id, int code,
                        std::string_view message) {
  return errorResponse(&id, code, message);
}

int hexDigit(char character) {
  if (character >= '0' && character <= '9') {
    return character - '0';
  }
  if (character >= 'a' && character <= 'f') {
    return character - 'a' + 10;
  }
  if (character >= 'A' && character <= 'F') {
    return character - 'A' + 10;
  }
  return -1;
}

std::optional<std::filesystem::path> filePathFromUri(std::string_view uri) {
  constexpr std::string_view prefix = "file://";
  if (!uri.starts_with(prefix)) {
    return std::nullopt;
  }

  std::string decoded;
  uri.remove_prefix(prefix.size());
  decoded.reserve(uri.size());
  for (std::size_t index = 0; index < uri.size(); ++index) {
    if (uri[index] == '%' && index + 2 < uri.size()) {
      const int high = hexDigit(uri[index + 1]);
      const int low = hexDigit(uri[index + 2]);
      if (high >= 0 && low >= 0) {
        decoded.push_back(static_cast<char>((high << 4) | low));
        index += 2;
        continue;
      }
    }
    decoded.push_back(uri[index]);
  }

  return std::filesystem::path(decoded);
}

std::filesystem::path canonicalPath(const std::filesystem::path &path) {
  std::error_code error;
  std::filesystem::path absolute = std::filesystem::absolute(path, error);
  if (error) {
    absolute = path;
    error.clear();
  }
  std::filesystem::path canonical =
      std::filesystem::weakly_canonical(absolute, error);
  return error ? absolute.lexically_normal() : canonical;
}

std::string authoredFileUriFromPath(const std::filesystem::path &path) {
  const std::string text = path.lexically_normal().generic_string();
  constexpr char hex[] = "0123456789ABCDEF";
  std::string uri = "file://";
  for (unsigned char character : text) {
    const bool unreserved = std::isalnum(character) != 0 || character == '-' ||
                            character == '_' || character == '.' ||
                            character == '~' || character == '/' ||
                            character == ':';
    if (unreserved) {
      uri += static_cast<char>(character);
    } else {
      uri += '%';
      uri += hex[character >> 4U];
      uri += hex[character & 0x0FU];
    }
  }
  return uri;
}

std::string fileUriFromPath(const std::filesystem::path &path) {
  return authoredFileUriFromPath(canonicalPath(path));
}

// Compare incidental URI aliases without replacing the retained authored key.
// The final component is never resolved: a file symlink may now point
// elsewhere. Intermediate symlinks remain in the key, so retargeting them still
// matches their authored spelling even when the resolved parent directory
// changes.
bool sameNotificationEntry(const std::filesystem::path &left,
                           const std::filesystem::path &right) {
  return left.filename() == right.filename() &&
         canonicalPath(left.parent_path()) ==
             canonicalPath(right.parent_path());
}

std::string documentKeyFromUri(std::string_view uri) {
  const std::optional<std::filesystem::path> path = filePathFromUri(uri);
  return path ? fileUriFromPath(*path) : std::string(uri);
}

std::string uriForSource(std::string_view source, std::string_view rootPath,
                         std::string_view rootUri) {
  return source.empty() || source == rootPath
             ? std::string(rootUri)
             : fileUriFromPath(std::filesystem::path(source));
}

std::string sourceForSpan(const lang::SourceSpan &span,
                          const lang::SourceManager &sources,
                          std::string_view rootPath,
                          std::string_view rootSource) {
  if (const std::string *source = sources.find(span.source)) {
    return *source;
  }
  return span.source.empty() || span.source == rootPath
             ? std::string(rootSource)
             : std::string{};
}

// One compiler diagnostic batch may refer to a large source hundreds of
// times through primary, related and repair spans. Retain one immutable text
// per source, and compute its wire positions once while the snapshot is live.
class DiagnosticConverter {
public:
  DiagnosticConverter(const lang::SourceManager &sources,
                      std::string_view rootPath, std::string_view rootUri,
                      std::string_view rootSource)
      : sources(sources), rootPath(rootPath), rootUri(rootUri),
        rootSource(rootSource) {}

  LspDiagnostic convert(const lang::Diagnostic &diagnostic) {
    LspDiagnostic result{.diagnostic = diagnostic};
    locate(result, diagnostic.primary);
    result.related.reserve(diagnostic.related.size());
    result.fixes.reserve(diagnostic.fixes.size());
    for (const auto &related : diagnostic.related) {
      auto &entry = result.related.emplace_back();
      entry.related = related;
      locate(entry, related.span);
    }
    for (const auto &fix : diagnostic.fixes) {
      auto &entry = result.fixes.emplace_back();
      entry.fix = fix;
      entry.sourceKnown = locate(entry, fix.span);
    }
    return result;
  }

private:
  struct Source {
    std::string uri;
    std::shared_ptr<const std::string> text;
    SourcePositionIndex positions;
    bool known;
  };

  template <typename Location>
  bool locate(Location &location, const lang::SourceSpan &span) {
    auto it = indexed.find(span.source);
    if (it == indexed.end()) {
      const auto *found = sources.find(span.source);
      const bool root = span.source.empty() || span.source == rootPath;
      std::string_view bytes;
      if (root)
        bytes = rootSource;
      else if (found)
        bytes = *found;
      auto text = std::make_shared<const std::string>(bytes);
      it = indexed
               .emplace(span.source,
                        Source{uriForSource(span.source, rootPath, rootUri),
                               text, SourcePositionIndex(*text),
                               found != nullptr || root})
               .first;
    }
    const auto &source = it->second;
    location.uri = source.uri;
    location.source = source.text;
    location.range = {source.positions.at(span.start),
                      source.positions.at(std::max(span.start, span.end))};
    return source.known;
  }

  const lang::SourceManager &sources;
  std::string_view rootPath, rootUri, rootSource;
  std::unordered_map<std::string, Source> indexed;
};

JsonValue diagnosticRangeJson(const LspRange &range) {
  return JsonObject{{"start", positionJson(range.start)},
                    {"end", positionJson(range.end)}};
}

std::string diagnosticMessage(const lang::Diagnostic &diagnostic,
                              bool fixAvailable = false) {
  std::string message = diagnostic.message;
  if (fixAvailable) {
    message += " (fix available)";
  }
  for (const std::string &hint : diagnostic.hints) {
    message += "\nhelp: " + hint;
  }
  return message;
}

void mergeDiagnosticRelatedInformation(LspDiagnostic &target,
                                       const LspDiagnostic &additional) {
  for (const LspRelatedDiagnostic &related : additional.related) {
    const bool duplicate = std::any_of(
        target.related.begin(), target.related.end(),
        [&](const LspRelatedDiagnostic &existing) {
          return existing.uri == related.uri &&
                 existing.related.span == related.related.span &&
                 existing.related.message == related.related.message;
        });
    if (!duplicate) {
      target.related.push_back(related);
      target.diagnostic.related.push_back(related.related);
    }
  }
}

JsonValue diagnosticJson(const LspDiagnostic &published,
                         bool includeRelatedInformation, bool includeData,
                         bool includeFixAvailability,
                         bool includeUnnecessaryTag,
                         bool includeDeprecatedTag) {
  const lang::Diagnostic &diagnostic = published.diagnostic;
  JsonObject result{{"range", diagnosticRangeJson(published.range)},
                    {"severity", static_cast<int>(diagnostic.severity)},
                    {"source", std::string(diagnosticSource)}};
  if (!diagnostic.code.empty()) {
    result["code"] = diagnostic.code;
  }

  const std::string message = diagnosticMessage(
      diagnostic, includeFixAvailability && hasAvailableRepair(published));
  result["message"] = message;

  JsonArray tags;
  for (const lang::DiagnosticTag tag : diagnostic.tags) {
    if ((tag == lang::DiagnosticTag::Unnecessary && includeUnnecessaryTag) ||
        (tag == lang::DiagnosticTag::Deprecated && includeDeprecatedTag)) {
      tags.push_back(static_cast<int>(tag));
    }
  }
  if (!tags.empty()) {
    result["tags"] = std::move(tags);
  }

  if (includeRelatedInformation && !published.related.empty()) {
    JsonArray relatedInformation;
    for (const LspRelatedDiagnostic &related : published.related) {
      JsonObject location{{"uri", related.uri},
                          {"range", diagnosticRangeJson(related.range)}};
      relatedInformation.push_back(
          JsonObject{{"location", std::move(location)},
                     {"message", related.related.message}});
    }
    result["relatedInformation"] = std::move(relatedInformation);
  }
  if (includeData) {
    JsonObject data;
    if (!published.repairSnapshot.empty())
      data["repairSnapshot"] = published.repairSnapshot;
    const std::string_view phase = lang::phaseName(diagnostic.phase);
    data["phase"] = std::string(phase);
    if (!diagnostic.group.empty()) {
      data["group"] = diagnostic.group;
    }
    if (!diagnostic.hints.empty()) {
      JsonArray hints;
      for (const std::string &hint : diagnostic.hints) {
        hints.push_back(hint);
      }
      data["hints"] = std::move(hints);
    }
    if (!published.fixes.empty()) {
      JsonArray fixes;
      for (std::size_t index = 0; index < published.fixes.size(); ++index) {
        const LspFixIt &fix = published.fixes[index];
        fixes.push_back(
            JsonObject{{"repairId", repairIdentity(fix, index)},
                       {"applicability",
                        std::string(applicabilityName(fix.fix.applicability))},
                       {"uri", fix.uri},
                       {"range", diagnosticRangeJson(fix.range)},
                       {"replacement", fix.fix.replacement},
                       {"message", fix.fix.message}});
      }
      data["fixes"] = std::move(fixes);
    }
    result["data"] = std::move(data);
  }
  return result;
}

bool diagnosticIntersects(const LspDiagnostic &diagnostic,
                          const LspRange &requestedRange) {
  return rangesIntersect(diagnostic.range, requestedRange);
}

bool diagnosticRequested(const LspDiagnostic &diagnostic,
                         const JsonValue *requestedDiagnostics,
                         bool includeFixAvailability, bool requireSnapshot) {
  const JsonArray *requestedValues = requestedDiagnostics != nullptr
                                         ? requestedDiagnostics->getAsArray()
                                         : nullptr;
  if (requestedValues == nullptr) {
    return false;
  }
  // A range request may precede the client's diagnostic cache. Explicitly
  // supplied diagnostics still have to match the current publication.
  if (requestedValues->empty())
    return true;
  for (const JsonValue &requested : *requestedValues) {
    if (requireSnapshot &&
        (diagnostic.repairSnapshot.empty() ||
         stringMember(member(&requested, "data"), "repairSnapshot") !=
             diagnostic.repairSnapshot))
      continue;
    const std::optional<LspRange> range =
        rangeMember(member(&requested, "range"));
    if (!range || !samePosition(range->start, diagnostic.range.start) ||
        !samePosition(range->end, diagnostic.range.end)) {
      continue;
    }
    if (stringMember(&requested, "code") != diagnostic.diagnostic.code) {
      continue;
    }
    if (stringMember(&requested, "source") != diagnosticSource) {
      continue;
    }
    if (stringMember(&requested, "message") !=
        diagnosticMessage(diagnostic.diagnostic,
                          includeFixAvailability &&
                              hasAvailableRepair(diagnostic))) {
      continue;
    }
    return true;
  }
  return false;
}

JsonValue codeActionJson(const CodeActionCandidate &candidate,
                         bool documentChanges, bool includeRelatedInformation,
                         bool includeDiagnosticData, bool includePreferred,
                         bool includeUnnecessaryTag,
                         bool includeDeprecatedTag) {
  const std::string title =
      candidate.fixes.front().fix.message.empty()
          ? (candidate.diagnostic.diagnostic.code.empty()
                 ? "Apply suggested fix"
                 : "Apply fix for " + candidate.diagnostic.diagnostic.code)
          : candidate.fixes.front().fix.message;
  JsonArray diagnostics;
  diagnostics.push_back(diagnosticJson(
      candidate.diagnostic, includeRelatedInformation, includeDiagnosticData,
      true, includeUnnecessaryTag, includeDeprecatedTag));
  JsonObject action{{"title", title},
                    {"kind", "quickfix"},
                    {"diagnostics", std::move(diagnostics)}};
  if (includePreferred) {
    action["isPreferred"] = candidate.preferred;
  }

  JsonArray edits;
  for (const auto &fix : candidate.fixes) {
    edits.push_back(JsonObject{{"range", diagnosticRangeJson(fix.range)},
                               {"newText", fix.fix.replacement}});
  }

  JsonObject workspaceEdit;
  if (documentChanges) {
    JsonObject textDocument{{"uri", candidate.fixes.front().uri},
                            {"version", candidate.version
                                            ? JsonValue(*candidate.version)
                                            : JsonValue(nullptr)}};
    JsonArray changes;
    changes.push_back(JsonObject{{"textDocument", std::move(textDocument)},
                                 {"edits", std::move(edits)}});
    workspaceEdit["documentChanges"] = std::move(changes);
  } else {
    JsonObject changes;
    changes[candidate.fixes.front().uri] = std::move(edits);
    workspaceEdit["changes"] = std::move(changes);
  }
  action["edit"] = std::move(workspaceEdit);
  return action;
}

std::optional<SemanticClassification>
basicSemanticType(const lang::Token &token,
                  std::optional<lang::LexicalTokenClass> lexical) {
  // Tree-sitter has a more precise capture (@keyword.directive.define) than
  // the LSP semantic-token vocabulary.
  if (!lexical || token.kind == lang::TokenKind::HASH_DEFINE)
    return std::nullopt;
  switch (*lexical) {
  case lang::LexicalTokenClass::Keyword:
    return SemanticClassification{Keyword, 0};
  case lang::LexicalTokenClass::BuiltinValue:
    // Leave @boolean, @constant.builtin and @variable.builtin in place.
    return std::nullopt;
  case lang::LexicalTokenClass::Type:
    return SemanticClassification{Type, 0};
  case lang::LexicalTokenClass::String:
    return SemanticClassification{String, 0};
  case lang::LexicalTokenClass::Number:
    return SemanticClassification{Number, 0};
  case lang::LexicalTokenClass::Operator:
    return SemanticClassification{Operator, 0};
  case lang::LexicalTokenClass::Directive:
    return SemanticClassification{Macro, 0};
  case lang::LexicalTokenClass::Attribute:
    return SemanticClassification{Decorator, 0};
  case lang::LexicalTokenClass::Target:
    return SemanticClassification{Variable, Readonly};
  }
  return std::nullopt;
}

// Lexical tokens and comments each arrive in byte order. Track their UTF-16
// positions independently so a long line is scanned once per stream.
class SemanticTokenWriter {
public:
  SemanticTokenWriter(std::string_view source, std::vector<SemanticToken> &out)
      : source(source), out(out) {}

  void append(std::size_t start, std::size_t end,
              SemanticClassification classification) {
    auto gap = source.substr(offset, start - offset);
    for (auto newline = gap.find('\n'); newline != std::string_view::npos;
         newline = gap.find('\n')) {
      ++position.line;
      position.character = 0;
      gap.remove_prefix(newline + 1);
    }
    position.character += utf16Length(gap);

    auto span = source.substr(start, end - start);
    while (!span.empty()) {
      const auto newline = span.find('\n');
      const auto segment = span.substr(0, newline);
      if (!segment.empty()) {
        const auto length = utf16Length(segment);
        out.push_back(
            {position, length, classification.type, classification.modifiers});
        position.character += length;
      }
      if (newline == std::string_view::npos)
        break;
      ++position.line;
      position.character = 0;
      span.remove_prefix(newline + 1);
    }
    offset = end;
  }

private:
  std::string_view source;
  std::vector<SemanticToken> &out;
  std::size_t offset = 0;
  Position position;
};

void collectCommentTokens(std::string_view source,
                          std::vector<SemanticToken> &result,
                          std::string_view original) {
  SemanticTokenWriter writer(original, result);
  for (const auto &[start, end] : lang::commentRanges(source))
    writer.append(start, end, {Comment, 0});
}

SemanticClassification classificationForSymbol(const lang::SymbolRecord &symbol,
                                               lang::OccurrenceRole roles) {
  std::uint32_t type = Variable;
  switch (symbol.kind) {
  case lang::SymbolKind::Namespace:
  case lang::SymbolKind::NamespaceAlias:
    type = Namespace;
    break;
  case lang::SymbolKind::TypeAlias:
  case lang::SymbolKind::Concept:
    type = Type;
    break;
  case lang::SymbolKind::Class:
    type = Class;
    break;
  case lang::SymbolKind::Struct:
    type = Struct;
    break;
  case lang::SymbolKind::Enum:
    type = Enum;
    break;
  case lang::SymbolKind::Enumerator:
    type = EnumMember;
    break;
  case lang::SymbolKind::Constructor:
  case lang::SymbolKind::Destructor:
  case lang::SymbolKind::Method:
  case lang::SymbolKind::Operator:
    type = Method;
    break;
  case lang::SymbolKind::Function:
    type = Function;
    break;
  case lang::SymbolKind::Macro:
    type = Macro;
    break;
  case lang::SymbolKind::Field:
    type = Property;
    break;
  case lang::SymbolKind::GlobalVariable:
  case lang::SymbolKind::LocalVariable:
  case lang::SymbolKind::LambdaCapture:
    type = Variable;
    break;
  case lang::SymbolKind::Parameter:
  case lang::SymbolKind::RequirementParameter:
  case lang::SymbolKind::ValueParameter:
    type = Parameter;
    break;
  case lang::SymbolKind::TypeParameter:
  case lang::SymbolKind::LifetimeParameter:
    type = TypeParameter;
    break;
  }

  std::uint32_t modifiers = 0;
  if (lang::hasRole(roles, lang::OccurrenceRole::Declaration)) {
    modifiers |= Declaration;
  }
  if (lang::hasRole(roles, lang::OccurrenceRole::Definition)) {
    modifiers |= Definition;
  }
  if (symbol.defaultLibrary) {
    modifiers |= DefaultLibrary;
  }
  if (symbol.staticMember || symbol.internalLinkage) {
    modifiers |= Static;
  }
  switch (symbol.kind) {
  case lang::SymbolKind::Enumerator:
  case lang::SymbolKind::ValueParameter:
    modifiers |= Readonly;
    break;
  case lang::SymbolKind::Field:
  case lang::SymbolKind::GlobalVariable:
  case lang::SymbolKind::LocalVariable:
  case lang::SymbolKind::Parameter:
  case lang::SymbolKind::RequirementParameter:
  case lang::SymbolKind::LambdaCapture:
    if (!symbol.mutableBinding) {
      modifiers |= Readonly;
    }
    break;
  default:
    break;
  }
  if (symbol.kind == lang::SymbolKind::LocalVariable ||
      symbol.kind == lang::SymbolKind::Parameter ||
      symbol.kind == lang::SymbolKind::LambdaCapture) {
    modifiers |= FunctionScope;
  }
  return SemanticClassification{type, modifiers};
}

void applyResolvedSymbolClassifications(
    const std::vector<lang::Token> &tokens,
    std::vector<std::optional<SemanticClassification>> &classifications,
    const lang::FrontendResult &snapshot, lang::SourceUnitId sourceUnit) {
  const lang::SemanticDatabase &database = snapshot.semantics.database();
  std::unordered_map<std::size_t, std::size_t> tokenAt;
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    if (tokens[index].kind == lang::TokenKind::IDENTIFIER) {
      tokenAt.emplace(tokens[index].position, index);
    }
  }
  for (const lang::SemanticOccurrence &occurrence :
       database.occurrences(sourceUnit)) {
    if (occurrence.symbol == 0 ||
        !snapshot.semantics.canPresent(sourceUnit, occurrence,
                                       snapshot.sourceGraph)) {
      continue;
    }
    const auto token = tokenAt.find(occurrence.span.start);
    if (token == tokenAt.end() ||
        tokens[token->second].position + tokens[token->second].lexeme.size() !=
            occurrence.span.end) {
      continue;
    }
    const lang::SymbolRecord *symbol = database.findSymbol(occurrence.symbol);
    if (symbol == nullptr || !snapshot.semantics.canPresent(
                                 sourceUnit, *symbol, snapshot.sourceGraph)) {
      continue;
    }
    classifications[token->second] =
        classificationForSymbol(*symbol, occurrence.roles);
  }
}

std::vector<std::optional<lang::ConfigurationTokenKind>>
configurationTokenRoles(const std::vector<lang::Token> &tokens,
                        const lang::SourceUnit *unit) {
  std::vector<std::optional<lang::ConfigurationTokenKind>> roles(tokens.size());
  if (unit == nullptr || unit->configurationTokens.empty()) {
    return roles;
  }

  std::unordered_map<std::size_t, std::size_t> tokenAt;
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    tokenAt.emplace(tokens[index].position, index);
  }
  for (const lang::ConfigurationToken &configuration :
       unit->configurationTokens) {
    const auto token = tokenAt.find(configuration.span.start);
    if (token == tokenAt.end() ||
        tokens[token->second].position + tokens[token->second].lexeme.size() !=
            configuration.span.end) {
      continue;
    }
    roles[token->second] = configuration.kind;
  }
  return roles;
}

std::vector<SemanticToken>
collectSemanticTokens(std::string_view source,
                      const lang::FrontendResult *snapshot = nullptr,
                      lang::SourceUnitId sourceUnit = 0) {
  // Use original bytes for UTF-16 positions but skip prose during both
  // GTI tokenization and comment recognition.
  const auto *resolved = snapshot && sourceUnit
                             ? snapshot->sourceGraph.findUnit(sourceUnit)
                             : nullptr;
  std::string code(source);
  if (resolved)
    for (auto [begin, end] : resolved->proceduralText)
      for (auto i = begin; i < end && i < code.size(); ++i)
        if (code[i] != '\n' && code[i] != '\r')
          code[i] = ' ';
  lang::Lexer lexer;
  const std::vector<lang::Token> tokens = lexer.scan(code);
  std::vector<std::optional<SemanticClassification>> classifications;
  std::vector<bool> inactive(tokens.size(), false);
  const lang::SourceUnit *unit = nullptr;
  if (snapshot != nullptr && sourceUnit != 0) {
    unit = snapshot->sourceGraph.findUnit(sourceUnit);
    if (unit != nullptr) {
      std::size_t inactiveIndex = 0;
      for (std::size_t index = 0; index < tokens.size(); ++index) {
        const std::size_t start = tokens[index].position;
        const std::size_t end = start + tokens[index].lexeme.size();
        while (inactiveIndex < unit->inactiveSpans.size() &&
               unit->inactiveSpans[inactiveIndex].end <= start) {
          ++inactiveIndex;
        }
        inactive[index] = inactiveIndex < unit->inactiveSpans.size() &&
                          start < unit->inactiveSpans[inactiveIndex].end &&
                          end > unit->inactiveSpans[inactiveIndex].start;
      }
    }
  }
  const std::vector<std::optional<lang::ConfigurationTokenKind>>
      configurationRoles = configurationTokenRoles(tokens, unit);
  const auto lexicalClasses = lang::classifyTokens(tokens);
  classifications.reserve(tokens.size());
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    classifications.push_back(
        basicSemanticType(tokens[index], lexicalClasses[index]));
  }
  if (snapshot != nullptr && sourceUnit != 0) {
    for (std::size_t index = 0; index < tokens.size(); ++index) {
      if (tokens[index].kind == lang::TokenKind::IDENTIFIER &&
          !configurationRoles[index] && tokens[index].lexeme != "discard" &&
          tokens[index].lexeme != "target" &&
          (!classifications[index] ||
           (classifications[index]->type != String &&
            classifications[index]->type != Decorator &&
            classifications[index]->type != Keyword))) {
        if (inactive[index]) {
          classifications[index] = SemanticClassification{Variable, 0};
        } else {
          classifications[index].reset();
        }
      }
    }
    applyResolvedSymbolClassifications(tokens, classifications, *snapshot,
                                       sourceUnit);
    const auto moduleName = [&](const lang::SourceSpan &span,
                                std::uint32_t modifiers) {
      auto token =
          std::lower_bound(tokens.begin(), tokens.end(), span.start,
                           [](const lang::Token &token, std::size_t start) {
                             return token.position < start;
                           });
      for (; token != tokens.end() && token->position < span.end; ++token)
        if (token->kind == lang::TokenKind::IDENTIFIER)
          classifications[static_cast<std::size_t>(token - tokens.begin())] =
              SemanticClassification{Namespace, modifiers};
    };
    const auto standardModule = [&](const lang::SourceUnit *target) {
      return target && target->role == lang::SourceUnitRole::StandardLibrary &&
             snapshot->sourceGraph.isCompilerTrusted(target->id);
    };
    for (const auto &import : snapshot->sourceGraph.imports()) {
      if (import.requester != sourceUnit || import.quoted)
        continue;
      const auto *target = import.target
                               ? snapshot->sourceGraph.findUnit(*import.target)
                               : nullptr;
      const std::uint32_t modifiers =
          standardModule(target) ? std::uint32_t{DefaultLibrary} : 0U;
      for (const auto &span : import.segmentSpans)
        moduleName(span, modifiers);
    }
    if (unit) {
      const std::uint32_t modifiers =
          standardModule(unit) ? std::uint32_t{DefaultLibrary} : 0U;
      if (unit->moduleDeclarationSpan)
        moduleName(*unit->moduleDeclarationSpan, modifiers | Declaration);
      if (unit->implementationDeclarationSpan)
        moduleName(*unit->implementationDeclarationSpan, modifiers);
    }
  }
  for (std::size_t index = 0; index < configurationRoles.size(); ++index) {
    if (!configurationRoles[index]) {
      continue;
    }
    if (*configurationRoles[index] == lang::ConfigurationTokenKind::Flag) {
      classifications[index] = SemanticClassification{Macro, 0};
    } else {
      // The syntax query distinguishes defined(...) as @function.macro; an
      // LSP token would be less precise and take precedence in Neovim.
      classifications[index].reset();
    }
  }
  for (std::size_t index = 0; index < classifications.size(); ++index) {
    if (inactive[index]) {
      if (!classifications[index]) {
        if (configurationRoles[index]) {
          // Preserve defined(...)'s dedicated syntax capture in conditions.
          continue;
        }
        // Inactive punctuation needs an overlay too; leave active punctuation
        // to the syntax highlighter rather than inventing semantic identities.
        classifications[index] = SemanticClassification{Operator, 0};
      }
      classifications[index]->modifiers |= InactiveCode;
    }
  }

  std::vector<SemanticToken> result;
  SemanticTokenWriter writer(source, result);
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    if (classifications[index] && !tokens[index].lexeme.empty()) {
      const auto start = tokens[index].position;
      writer.append(start, start + tokens[index].lexeme.size(),
                    *classifications[index]);
    }
  }

  const auto lexicalCount = result.size();
  collectCommentTokens(code, result, source);
  std::inplace_merge(
      result.begin(), result.begin() + lexicalCount, result.end(),
      [](const SemanticToken &left, const SemanticToken &right) {
        return left.position.line < right.position.line ||
               (left.position.line == right.position.line &&
                left.position.character < right.position.character);
      });
  return result;
}

JsonValue semanticTokensJson(const std::vector<SemanticToken> &tokens) {
  JsonArray data;
  data.reserve(tokens.size() * 5);
  Position previous;

  for (const SemanticToken &token : tokens) {
    const std::uint32_t deltaLine = token.position.line - previous.line;
    const std::uint32_t deltaCharacter =
        deltaLine == 0 ? token.position.character - previous.character
                       : token.position.character;
    data.push_back(deltaLine);
    data.push_back(deltaCharacter);
    data.push_back(token.length);
    data.push_back(token.type);
    data.push_back(token.modifiers);
    previous = token.position;
  }

  return JsonObject{{"data", std::move(data)}};
}

int completionItemKind(lang::CompletionCandidateKind kind) {
  switch (kind) {
  case lang::CompletionCandidateKind::Snippet:
    return 15;
  case lang::CompletionCandidateKind::Method:
    return 2;
  case lang::CompletionCandidateKind::Function:
    return 3;
  case lang::CompletionCandidateKind::Field:
    return 5;
  case lang::CompletionCandidateKind::Variable:
  case lang::CompletionCandidateKind::Parameter:
    return 6;
  case lang::CompletionCandidateKind::Class:
    return 7;
  case lang::CompletionCandidateKind::Namespace:
    return 9;
  case lang::CompletionCandidateKind::Enum:
    return 13;
  case lang::CompletionCandidateKind::TypeAlias:
    return 18;
  case lang::CompletionCandidateKind::Enumerator:
    return 20;
  case lang::CompletionCandidateKind::Struct:
    return 22;
  case lang::CompletionCandidateKind::TypeParameter:
  case lang::CompletionCandidateKind::LifetimeParameter:
    return 25;
  }
  return 6;
}

// Retained `///` documentation as LSP MarkupContent. The value is the
// compiler-owned Markdown either way; the kind follows the client's declared
// documentationFormat support, mirroring hover's contentFormat handling.
JsonValue documentationJson(const std::string &markdown, bool markdownSupport) {
  return JsonObject{{"kind", markdownSupport ? "markdown" : "plaintext"},
                    {"value", markdown}};
}

JsonValue completionListJson(const lang::CompletionResult &completion,
                             std::string_view source, bool snippetSupport,
                             bool markdownDocumentation) {
  JsonArray items;
  items.reserve(completion.candidates.size());
  std::optional<SourcePositionIndex> positions;
  std::optional<std::pair<std::size_t, std::size_t>> previousSpan;
  JsonValue replacementRange(nullptr);
  for (const lang::CompletionCandidate &candidate : completion.candidates) {
    if (candidate.kind == lang::CompletionCandidateKind::Snippet &&
        !snippetSupport)
      continue;
    JsonObject item{{"label", candidate.label},
                    {"kind", completionItemKind(candidate.kind)},
                    {"filterText", candidate.label},
                    {"sortText", candidate.sortText}};
    if (!candidate.detail.empty()) {
      item["detail"] = candidate.detail;
    }
    if (candidate.documentationMarkdown) {
      item["documentation"] = documentationJson(
          *candidate.documentationMarkdown, markdownDocumentation);
    }

    const bool useSnippet = snippetSupport && candidate.snippet.has_value();
    const std::string &insertion =
        useSnippet ? *candidate.snippet : candidate.insertion;
    const auto span = std::pair{candidate.replacementRange.start,
                                candidate.replacementRange.end};
    if (span != previousSpan) {
      if (!positions)
        positions.emplace(source);
      replacementRange =
          rangeJson(*positions, span.first, span.second - span.first);
      previousSpan = span;
    }
    item["textEdit"] =
        JsonObject{{"range", replacementRange}, {"newText", insertion}};
    if (useSnippet) {
      item["insertTextFormat"] = 2;
    }
    items.push_back(std::move(item));
  }

  return JsonObject{{"isIncomplete", completion.isIncomplete},
                    {"items", std::move(items)}};
}

// LSP SymbolKind numbers for compiler-classified document symbols.
int lspSymbolKind(lang::DocumentSymbolKind kind) {
  switch (kind) {
  case lang::DocumentSymbolKind::Namespace:
    return 3;
  case lang::DocumentSymbolKind::Class:
    return 5;
  case lang::DocumentSymbolKind::Struct:
  case lang::DocumentSymbolKind::Union:
    return 23;
  case lang::DocumentSymbolKind::Interface:
  case lang::DocumentSymbolKind::Concept:
    return 11;
  case lang::DocumentSymbolKind::Enum:
    return 10;
  case lang::DocumentSymbolKind::Enumerator:
    return 22;
  case lang::DocumentSymbolKind::Function:
    return 12;
  case lang::DocumentSymbolKind::Method:
  case lang::DocumentSymbolKind::Destructor:
    return 6;
  case lang::DocumentSymbolKind::Constructor:
    return 9;
  case lang::DocumentSymbolKind::Operator:
    return 25;
  case lang::DocumentSymbolKind::Field:
    return 8;
  case lang::DocumentSymbolKind::Variable:
    return 13;
  case lang::DocumentSymbolKind::TypeAlias:
    return 5;
  }
  return 13;
}

JsonArray
documentSymbolArray(const std::vector<lang::DocumentSymbolInfo> &symbols,
                    const SourcePositionIndex &source) {
  JsonArray result;
  for (const lang::DocumentSymbolInfo &symbol : symbols) {
    JsonObject json{
        {"name", symbol.name},
        {"kind", lspSymbolKind(symbol.kind)},
        {"range", rangeJson(source, symbol.range.start,
                            symbol.range.end - symbol.range.start)},
        {"selectionRange",
         rangeJson(source, symbol.selectionRange.start,
                   symbol.selectionRange.end - symbol.selectionRange.start)}};
    if (!symbol.detail.empty()) {
      json["detail"] = symbol.detail;
    }
    if (!symbol.children.empty()) {
      json["children"] = documentSymbolArray(symbol.children, source);
    }
    result.push_back(std::move(json));
  }
  return result;
}

void flattenDocumentSymbols(
    const std::vector<lang::DocumentSymbolInfo> &symbols,
    const std::string &container, const std::string &clientUri,
    const SourcePositionIndex &source, JsonArray &result) {
  for (const lang::DocumentSymbolInfo &symbol : symbols) {
    JsonObject json{
        {"name", symbol.name},
        {"kind", lspSymbolKind(symbol.kind)},
        {"location", JsonObject{{"uri", clientUri},
                                {"range", rangeJson(source, symbol.range.start,
                                                    symbol.range.end -
                                                        symbol.range.start)}}}};
    if (!container.empty()) {
      json["containerName"] = container;
    }
    result.push_back(std::move(json));
    flattenDocumentSymbols(symbol.children, symbol.name, clientUri, source,
                           result);
  }
}

// Why a document's analysis was scheduled. Edits are debounced; opening a
// document and project-wide invalidation run at once. Only an analysis the
// document did not ask for itself (a dependency or project change) can change
// the semantic tokens a client already holds without the client knowing, so
// only those publications may request a token refresh.
enum class AnalysisTrigger {
  Opened,
  DocumentChanged,
  DependencyChanged,
  ProjectChanged,
};

struct AnalysisInputs {
  std::unordered_map<std::string, std::string> sourceOverrides;
  // Content generations of every open document captured with the request.
  // Publication compares them with `contentGenerations`, never with another
  // document's analysis generation: re-analysing an unchanged dependency must
  // not invalidate the dependants that already used its current text.
  std::unordered_map<std::string, std::uint64_t> documentGenerations;
  lang::lsp::FrontendSourceSnapshot frontendSources;
  std::uint64_t traceId = 0;
};

struct AnalysisRequest {
  bool traceInstanceRequests = false;
  std::string uri;
  std::string source;
  std::optional<std::int64_t> version;
  std::uint64_t generation = 0;
  AnalysisTrigger trigger = AnalysisTrigger::Opened;
  // Charged under the scheduler lock for the lifetime of this request.
  std::size_t admittedSourceBytes = 0;
  // Earliest start time; see `minimumUpdateDebounce`.
  SteadyClock::time_point readyAt{};
  // A raw-pointer audit of an already published generation; see
  // `runAuditWorker`. Ordinary analyses never run the audit.
  bool audit = false;
  bool appliedPublishedFix = false;
  bool singleLineProgressiveEdit = false;
  std::optional<lang::EditedLookupRange> editedRange;
  std::optional<lang::Diagnostic> priorLookup;
  unsigned remainingCompleteMirEdits = 0;
  SteadyClock::time_point scheduledAt{};
  std::uint64_t includeDiscoveryGeneration = 0;
  std::optional<std::string> projectProfile;
  std::optional<std::string> projectEnvironment;
  std::shared_ptr<const AnalysisInputs> inputs;
  // Set when a newer edit supersedes this analysis while it runs; the
  // frontend then stops at its next safe point and nothing is published.
  std::shared_ptr<std::atomic<bool>> cancellation =
      std::make_shared<std::atomic<bool>>(false);
};

struct CompletionRequest {
  // Invalidation of any other source or of the project model changes this
  // identity. Edits to this document are checked byte-for-byte by the query.
  std::uint64_t surroundingInputsGeneration = 0;
  JsonValue id{nullptr};
  std::string idKey;
  std::string uri;
  std::filesystem::path entryPath;
  std::string source;
  std::uint64_t generation = 0;
  std::size_t byteOffset = 0;
  std::optional<std::string> projectProfile;
  std::optional<std::string> projectEnvironment;
  std::unordered_map<std::string, std::string> sourceOverrides;
  std::unordered_map<std::string, std::uint64_t> documentGenerations;
  lang::lsp::FrontendSourceSnapshot frontendSources;
  bool snippetSupport = false;
  bool markdownDocumentation = false;
  std::shared_ptr<std::atomic<bool>> cancellation =
      std::make_shared<std::atomic<bool>>(false);
};

struct ActiveCompletionRequest {
  // The worker owns the stable request until it erases this entry under the
  // same mutex that protects readers.
  const CompletionRequest &request;
  std::atomic<bool> &superseded;
};

enum class SemanticRequestKind {
  Tokens,
  Hover,
  Definition,
  References,
  Highlights,
  DocumentSymbols,
  PrepareRename,
  Rename,
  SignatureHelp,
  MacroExpansion,
};

struct PendingSemanticRequest {
  JsonValue id{nullptr};
  JsonValue params{nullptr};
  std::string idKey;
  std::string uri;
  std::uint64_t generation = 0;
  SemanticRequestKind kind = SemanticRequestKind::Hover;
};

struct CheckedDeclarations {
  std::vector<lang::HoverInfo> hovers;
  std::unordered_map<std::string, std::uint64_t> dependencies;
  std::unordered_map<std::string, std::uint64_t> documentGenerations;
  lang::lsp::FrontendSourceSnapshot inputs;
};

struct DocumentAnalysis {
  bool primaryClean = false;
  std::vector<lang::HoverInfo> declarationHovers;
  std::shared_ptr<const lang::EditorBodyDiagnostics> bodyContext;
  std::vector<LspDiagnostic> diagnostics;
  // Every loaded dependency's URI and the digest of the exact text read.
  std::unordered_map<std::string, std::uint64_t> dependencies;
  std::string rootPath;
  // The selected profile (or process option) enables the raw-pointer audit,
  // so a background audit of this generation should follow.
  bool auditAvailable = false;
  std::shared_ptr<const lang::FrontendResult> frontend;
  lang::FrontendWorkMetrics workMetrics;
  std::optional<lang::FrontendOptions> includeSuggestionOptions;
  std::uint64_t frontendElapsedMicroseconds = 0;
  // The signature-only analysis was rejected by MIR and the published result
  // comes from analysing again with library-only bodies.
  bool mirSignatureOnlyFallback = false;
  unsigned remainingCompleteMirEdits = 0;
  unsigned frontendPasses = 0;
  bool preambleAtRegistration = false;
  std::unordered_map<std::string, lang::lsp::FrontendSourceIdentity>
      sourceIdentities;
};

// Request-local state transferred between two crash-isolated compiler stages.
// No editor query can observe or mutate this program.
struct ParsedDocument {
  std::unique_ptr<lang::FrontendResult> frontend;
  lang::FrontendWorkMetrics metrics;
  std::uint64_t elapsed = 0;
};

struct BodyBaseline {
  bool importedRejection = false;
  std::string uri;
  std::string path;
  std::shared_ptr<const lang::EditorBodyDiagnostics> context;
  // Exact undo can replay a rejection without a context. A failed primary
  // check may additionally support rechecking independent bodies.
  std::shared_ptr<const std::string> rejectedSource;
  std::unordered_map<std::string, std::uint64_t> dependencies;
  std::unordered_map<std::string, std::uint64_t> documentGenerations;
  lang::lsp::FrontendSourceSnapshot inputs;
  std::vector<LspDiagnostic> diagnostics;
};

struct AnalysisSnapshot {
  std::uint64_t lastUse = 0;
  bool evicted = false;
  std::size_t loadedSourceBytes = 0;
  std::uint64_t generation = 0;
  std::string rootPath;
  // Released as soon as the root's generation advances; see
  // `advanceAnalysisGenerationLocked`. Every reader requires a current
  // generation and a non-null frontend.
  std::shared_ptr<const lang::FrontendResult> frontend;
  // Shares the frontend above. Drop both together on eviction.
  std::shared_ptr<const BodyBaseline> body;
  std::shared_ptr<const IndexedEditorSource> hoverSource;

  // Called under the server state lock and shared by hover readers.
  void indexHoverSource(const std::string &source) {
    if (!hoverSource)
      hoverSource = std::make_shared<IndexedEditorSource>(source);
  }

  // Copied from the frontend so dependency invalidation can still read it
  // after a stale frontend has been released.
  bool includeSuggestionsRequested = false;
  unsigned remainingCompleteMirEdits = 0;
};

struct CachedSemanticTokens {
  std::uint64_t generation = 0;
  std::vector<SemanticToken> tokens;
};

struct DiagnosticPublication {
  std::string uri;
  std::optional<std::int64_t> version;
  std::vector<LspDiagnostic> diagnostics;
};

// Immutable driver-owned inputs for one editor analysis. Project resolution is
// deliberately read-only: it never fetches, builds, or mutates the workspace.
// A discovery miss preserves standalone-file behavior; every other project
// failure is retained as a structured diagnostic while frontend recovery
// continues without inventing a partial package graph.
struct ProjectAnalysisInputs {
  std::vector<lang::DeclarationGenerationRegistration> generations;
  std::vector<std::filesystem::path> generationInputs;
  std::shared_ptr<const lang::TrackedOutputEvaluator> outputEvaluator;
  std::filesystem::path outputTargetRoot;
  bool configurationValid = true;
  lang::RawPointerAuditMode rawPointerAudit = lang::RawPointerAuditMode::Off;
  bool rawPointerAuditLibraryFindings = false;
  lang::driver::AnalysisConfiguration configuration;
  // The root package's [limits] (the same resolution builds use); defaults
  // for a standalone file.
  lang::CompileLimits compileLimits;
  std::vector<lang::PackageSourceRoot> packageSourceRoots;
  lang::WarningPolicy warnings;
  lang::driver::PackageWarningPolicy packageWarnings;
  lang::SourceManager sources;
  std::vector<lang::Diagnostic> diagnostics;
  bool requireEntryPoint = false;
  lang::ProgramRequest program;
  std::vector<lang::IncludeSearchRoot> includeSearchRoots;
};

// A save can change project membership without a filesystem-watcher event.
// Observe only the compiler's leading declaration, so body-only saves retain
// the existing no-reanalysis behavior. No project resolution or build occurs.
std::optional<std::uint64_t>
savedModuleHeaderDigest(const std::filesystem::path &path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error))
    return std::nullopt;
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return std::nullopt;
  lang::Lexer lexer;
  const auto tokens = lexer.scanModuleHeader(input, path.string());
  if (input.bad())
    return std::nullopt;
  if (!lang::startsModuleDeclaration(tokens))
    return 0;
  return lang::sourceTextDigest(
      std::string_view(lexer.sourceText()).substr(0, tokens.back().position));
}

ProjectAnalysisInputs resolveProjectAnalysisInputs(
    const std::filesystem::path &entryPath,
    const std::optional<std::string> &requestedProfile,
    const std::optional<std::string> &requestedEnvironment,
    std::optional<lang::ExecutionProfile> executionProfileOverride,
    std::optional<lang::RawPointerAuditMode> rawPointerAuditOverride,
    std::optional<std::size_t> errorLimitOverride,
    const lang::StandardLibraryLayout &standardLibrary,
    const std::unordered_map<std::string, std::string> &overlays,
    const std::atomic<bool> *cancellation) {
  const lang::TargetInfo host = lang::TargetInfo::host();
  ProjectAnalysisInputs result{
      .rawPointerAudit =
          rawPointerAuditOverride.value_or(lang::RawPointerAuditMode::Off),
      .configuration = lang::driver::AnalysisConfiguration(
          host,
          executionProfileOverride.value_or(
              lang::ExecutionProfile::SingleThreaded),
          lang::driver::RuntimeProfile::Hosted)};

  if (errorLimitOverride)
    result.compileLimits.errorLimit = *errorLimitOverride;
  lang::driver::ProjectFactsResult project = lang::driver::resolveProjectFacts(
      entryPath.parent_path(), std::nullopt, {},
      {.environment = requestedEnvironment}, entryPath);
  if (!project.succeeded()) {
    if (project.status != lang::driver::ProjectFactsStatus::DiscoveryFailure) {
      result.sources = std::move(project.sources);
      result.diagnostics = std::move(project.diagnostics);
    } else {
      result.includeSearchRoots.push_back(
          {entryPath.parent_path(), std::nullopt, {}});
    }
    return result;
  }

  const lang::driver::ProjectFacts &facts = *project.facts;
  result.compileLimits = facts.compileLimits();
  if (errorLimitOverride)
    result.compileLimits.errorLimit = *errorLimitOverride;
  const std::string &profileName =
      requestedProfile ? *requestedProfile : facts.defaultProfileName();
  const auto *profile = facts.findProfile(profileName);
  if (profile == nullptr) {
    result.configurationValid = false;
    lang::Diagnostic diagnostic = lang::makeDiagnostic(
        "GTI-B1202", lang::DiagnosticPhase::Driver,
        lang::SourceSpan{canonicalPath(entryPath).string(), 0, 1, 1},
        "Unknown build profile '" + profileName + "'.");
    std::string available;
    for (const auto &candidate : facts.profiles()) {
      if (!available.empty()) {
        available += ", ";
      }
      available += "'" + candidate.name + "'";
    }
    diagnostic.hints.push_back(
        "Select an available editor profile: " + available + ".");
    result.diagnostics.push_back(std::move(diagnostic));
    return result;
  }
  const auto *projectTarget =
      facts.selectedTargetName() ? facts.findTarget(*facts.selectedTargetName())
                                 : facts.targetForSource(entryPath);
  if (projectTarget)
    result.program.environment = projectTarget->environment;
  const std::optional<lang::driver::AnalysisConfiguration>
      projectConfiguration = facts.analysisConfiguration(
          profileName, host, lang::driver::RuntimeProfile::Hosted,
          projectTarget ? std::optional<std::string_view>(projectTarget->name)
                        : std::nullopt);
  if (projectConfiguration) {
    result.configuration = *projectConfiguration;
  } else {
    result.configuration = lang::driver::AnalysisConfiguration(
        host, lang::ExecutionProfile::SingleThreaded,
        lang::driver::RuntimeProfile::Hosted, facts.configurationFlags());
  }
  if (executionProfileOverride) {
    result.configuration = lang::driver::AnalysisConfiguration(
        result.configuration.target(), *executionProfileOverride,
        lang::driver::RuntimeProfile::Hosted,
        result.configuration.configurationFlags(),
        result.configuration.declaredConfigurationFlags());
  }
  // A build program imports its build dependencies, not the program's.
  const auto *buildProgram = facts.buildProgramSourceRoots(entryPath);
  result.packageSourceRoots =
      buildProgram ? *buildProgram : facts.packageSourceRoots();
  result.rawPointerAudit =
      rawPointerAuditOverride.value_or(profile->rawPointerAudit);
  result.rawPointerAuditLibraryFindings =
      profile->rawPointerAuditLibraryFindings;
  result.warnings = profile->warningPolicy;
  result.packageWarnings = facts.packageWarnings(profile->name);
  result.includeSearchRoots = lang::driver::projectIncludeSearchRoots(facts);
  if (projectTarget != nullptr &&
      (projectTarget->kind == lang::driver::ProjectTargetKind::Executable ||
       projectTarget->kind == lang::driver::ProjectTargetKind::Test) &&
      canonicalPath(projectTarget->root) == canonicalPath(entryPath)) {
    result.requireEntryPoint = true;
    result.program.testSuite =
        projectTarget->kind == lang::driver::ProjectTargetKind::Test;
  }
  // Use the same read-only peer collection as the driver. A shared module
  // inherits the selected target even when the editor opens it directly.
  if (const auto plan = facts.generationPlan();
      projectTarget && !buildProgram && plan &&
      plan->appliesTo(projectTarget->name)) {
    lang::FrontendOptions options;
    options.target = result.configuration.target();
    options.configurationFlags = result.configuration.configurationFlags();
    options.declaredConfigurationFlags =
        result.configuration.declaredConfigurationFlags();
    options.program = result.program;
    options.environment = result.program.environment;
    options.limits = result.compileLimits;
    options.cancellation = cancellation;
    auto prepared = lang::driver::prepareProjectDeclarationGeneration(
        options, *plan, projectTarget->name, profileName, projectTarget->root,
        result.packageSourceRoots, standardLibrary, overlays);
    result.generationInputs = std::move(prepared.inputs);
    for (const auto &input : prepared.macroInputs)
      result.generationInputs.push_back(input.root / input.path);
    result.generations = std::move(options.generations);
    if (prepared.outputEvaluator) {
      result.outputEvaluator = std::move(prepared.outputEvaluator);
      result.outputTargetRoot = canonicalPath(projectTarget->root);
      result.sources = std::move(project.sources);
    }
    if (!prepared.diagnostics.empty() || prepared.cancelled) {
      result.configurationValid = false;
      for (const auto &name : prepared.sources.names())
        result.sources.set(name, *prepared.sources.find(name));
      for (const auto &name : project.sources.names())
        if (!result.sources.find(name))
          result.sources.set(name, *project.sources.find(name));
      result.diagnostics = std::move(prepared.diagnostics);
    }
  }
  return result;
}

class LanguageServer {
public:
  explicit LanguageServer(
      lang::StandardLibraryLayout standardLibrary,
      std::optional<lang::ExecutionProfile> executionProfileOverride =
          std::nullopt,
      std::optional<lang::RawPointerAuditMode> rawPointerAuditOverride =
          std::nullopt,
      std::optional<std::size_t> errorLimitOverride = std::nullopt)
      : standardLibrary(std::move(standardLibrary)),
        executionProfileOverride(executionProfileOverride),
        rawPointerAuditOverride(rawPointerAuditOverride),
        errorLimitOverride(errorLimitOverride),
        frontendTracePath(frontendTracePathFromEnvironment()),
        completionWorker(std::optional<unsigned>{frontendWorkerStackSize},
                         [this] { runCompletionWorker(); }) {
    bodyWorker = llvm::thread(std::optional<unsigned>{frontendWorkerStackSize},
                              [this] { runBodyWorker(); });
    const unsigned workers = analysisWorkerCountFromEnvironment();
    analysisWorkers.reserve(workers);
    for (unsigned index = 0; index < workers; ++index) {
      analysisWorkers.emplace_back(
          std::optional<unsigned>{frontendWorkerStackSize},
          [this] { runAnalysisWorker(); });
    }
    // Frontend destruction recurses through deep syntax trees, so it gets
    // the same stack budget as the workers that built them.
    reclamationWorker =
        llvm::thread(std::optional<unsigned>{frontendWorkerStackSize},
                     [this] { runReclamationWorker(); });
    auditWorker = llvm::thread(std::optional<unsigned>{frontendWorkerStackSize},
                               [this] { runAuditWorker(); });
    preambleWorker =
        llvm::thread(std::optional<unsigned>{frontendWorkerStackSize},
                     [this] { runPreambleWorker(); });
  }

  ~LanguageServer() {
    stopCompletionWorker();
    stopAnalysisWorker();
    stopPreambleWorker();
    stopReclamationWorker();
    (void)stopAuditWorker();
  }

  // Stops the workers for process exit. An audit the compiler is still running
  // cannot be interrupted and may take tens of seconds; the protocol's `exit`
  // means terminate now, so in that case the process ends without running
  // destructors rather than making the editor wait for the audit.
  [[noreturn]] void exitProcess(int code) {
    stopCompletionWorker();
    stopAnalysisWorker();
    stopPreambleWorker();
    stopReclamationWorker();
    if (stopAuditWorker()) {
      std::exit(code);
    }
    lang::driver::worker::endWorkers();
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(code);
  }

  int run() {
    while (const std::optional<std::string> payload = readMessage()) {
      llvm::Expected<JsonValue> message = llvm::json::parse(*payload);
      if (!message) {
        llvm::consumeError(message.takeError());
        sendJson(errorResponse(nullptr, -32700, "Parse error"));
        continue;
      }

      if (message->getAsObject() == nullptr) {
        sendJson(errorResponse(nullptr, -32600, "Invalid Request"));
        continue;
      }

      try {
        if (handle(&*message)) {
          exitProcess(shutdownRequested ? 0 : 1);
        }
      } catch (const std::exception &error) {
        std::cerr << "LSP request failed: " << error.what() << '\n';
        sendJson(
            errorResponse(member(&*message, "id"), -32603, "Internal error"));
      } catch (...) {
        std::cerr << "LSP request failed with an unknown exception\n";
        sendJson(
            errorResponse(member(&*message, "id"), -32603, "Internal error"));
      }
    }
    stopCompletionWorker();
    stopAnalysisWorker();
    stopPreambleWorker();
    stopReclamationWorker();
    return 0;
  }

private:
  bool handle(const JsonValue *message) {
    const std::string method = stringMember(message, "method");
    const JsonValue *id = member(message, "id");
    const JsonValue *params = member(message, "params");

    if (shutdownRequested && method != "exit") {
      if (id != nullptr && !method.empty())
        sendJson(errorResponse(id, -32600, "Server has shut down"));
      return false;
    }

    if (method == "initialize") {
      sendJson(response(id, initializeResult(params)));
    } else if (method == "initialized") {
      registerWatchedFiles();
    } else if (method == "shutdown") {
      shutdownRequested = true;
      {
        const std::lock_guard lock(stateMutex);
        for (const auto &[uri, cancellation] : activeAnalysisCancellations)
          cancellation->store(true, std::memory_order_relaxed);
      }
      stopCompletionWorker();
      stopAnalysisWorker();
      sendJson(response(id, nullptr));
    } else if (method == "exit") {
      return true;
    } else if (method == "textDocument/didOpen") {
      didOpen(params);
    } else if (method == "textDocument/didChange") {
      didChange(params);
    } else if (method == "textDocument/didSave") {
      didSave(params);
    } else if (method == "textDocument/didClose") {
      didClose(params);
    } else if (method == "workspace/didChangeWatchedFiles") {
      didChangeWatchedFiles(params);
    } else if (method == "workspace/didChangeConfiguration") {
      didChangeConfiguration(params);
    } else if (method == "$/cancelRequest") {
      cancelRequest(params);
    } else if (method == "textDocument/semanticTokens/full") {
      semanticTokens(id, params);
    } else if (method == "textDocument/hover") {
      hover(id, params);
    } else if (method == "textDocument/definition") {
      definition(id, params);
    } else if (method == "textDocument/references") {
      semanticFeature(id, params, SemanticRequestKind::References);
    } else if (method == "textDocument/documentHighlight") {
      semanticFeature(id, params, SemanticRequestKind::Highlights);
    } else if (method == "textDocument/documentSymbol") {
      semanticFeature(id, params, SemanticRequestKind::DocumentSymbols);
    } else if (method == "textDocument/prepareRename") {
      semanticFeature(id, params, SemanticRequestKind::PrepareRename);
    } else if (method == "textDocument/rename") {
      semanticFeature(id, params, SemanticRequestKind::Rename);
    } else if (method == "textDocument/signatureHelp") {
      semanticFeature(id, params, SemanticRequestKind::SignatureHelp);
    } else if (method == "gti/inspectMacroExpansion") {
      semanticFeature(id, params, SemanticRequestKind::MacroExpansion);
    } else if (method == "textDocument/completion") {
      completion(id, params);
    } else if (method == "textDocument/codeAction") {
      codeActions(id, params);
    } else if (method == "gti/embeddedLanguages") {
      JsonObject languages;
      if (const auto file = filePathFromUri(
              stringMember(member(params, "textDocument"), "uri")))
        for (const auto &[name, language] :
             lang::driver::projectEmbeddedLanguages(*file))
          languages[name] = language;
      sendJson(response(id, JsonValue(std::move(languages))));
    } else if (method == "textDocument/formatting") {
      documentFormatting(id, params);
    } else if (id != nullptr && !method.empty()) {
      sendJson(errorResponse(id, -32601, "Method not found"));
    }
    return false;
  }

  JsonValue initializeResult(const JsonValue *params) {
    if (const JsonValue *options = member(params, "initializationOptions")) {
      progressiveOpenDiagnostics =
          boolMember(options, "openFileDiagnostics", false);
      updateProjectSelection(member(options, "profile"),
                             member(options, "environment"));
    }
    markdownHover = supportsHoverFormat(params, "markdown");
    markdownCompletionDocumentation =
        supportsCompletionDocumentationMarkdown(params);
    markdownSignatureDocumentation =
        supportsSignatureDocumentationMarkdown(params);
    completionSnippets = supportsCompletionSnippets(params);
    semanticTokenRefreshSupport = supportsSemanticTokenRefresh(params);
    workspaceDocumentChanges = supportsWorkspaceDocumentChanges(params);
    watchedFilesDynamicRegistration =
        supportsWatchedFilesDynamicRegistration(params);
    diagnosticRelatedInformation = supportsDiagnosticRelatedInformation(params);
    diagnosticData = supportsDiagnosticData(params);
    diagnosticUnnecessaryTag =
        supportsDiagnosticTag(params, lang::DiagnosticTag::Unnecessary);
    diagnosticDeprecatedTag =
        supportsDiagnosticTag(params, lang::DiagnosticTag::Deprecated);
    codeActionLiterals = supportsCodeActionLiterals(params);
    preferredCodeActions = supportsPreferredCodeActions(params);
    hierarchicalDocumentSymbols = supportsHierarchicalDocumentSymbols(params);
    JsonObject sync{{"openClose", true}, {"change", 1}, {"save", true}};

    JsonArray tokenTypes;
    for (const char *type :
         {"keyword", "type", "typeParameter", "namespace", "class", "function",
          "method", "variable", "parameter", "property", "string", "number",
          "operator", "macro", "decorator", "comment", "enumMember", "struct",
          "enum"}) {
      tokenTypes.push_back(type);
    }
    JsonArray tokenModifiers;
    for (const char *modifier :
         {"declaration", "definition", "readonly", "defaultLibrary",
          "functionScope", "static", "inactiveCode"}) {
      tokenModifiers.push_back(modifier);
    }
    JsonObject legend{{"tokenTypes", std::move(tokenTypes)},
                      {"tokenModifiers", std::move(tokenModifiers)}};

    JsonObject semanticTokens{{"legend", std::move(legend)}, {"full", true}};

    JsonObject capabilities{
        {"positionEncoding", "utf-16"},
        {"textDocumentSync", std::move(sync)},
        {"semanticTokensProvider", std::move(semanticTokens)},
        {"documentFormattingProvider", true},
        {"hoverProvider", true},
        {"definitionProvider", true},
        {"referencesProvider", true},
        {"documentHighlightProvider", true},
        {"documentSymbolProvider", true},
        {"experimental",
         JsonObject{{"embeddedLanguagesProvider", true},
                    {"macroExpansionProvider",
                     JsonObject{{"method", "gti/inspectMacroExpansion"},
                                {"readOnly", true}}}}},
        {"signatureHelpProvider",
         JsonObject{{"triggerCharacters", JsonArray{"(", ","}},
                    {"retriggerCharacters", JsonArray{","}}}},
        {"renameProvider", JsonObject{{"prepareProvider", true}}}};
    if (codeActionLiterals) {
      capabilities["codeActionProvider"] =
          JsonObject{{"codeActionKinds", JsonArray{"quickfix"}},
                     {"resolveProvider", false}};
    }
    JsonArray triggers;
    for (const char *trigger : {".", ">", ":"}) {
      triggers.push_back(trigger);
    }
    capabilities["completionProvider"] = JsonObject{
        {"triggerCharacters", std::move(triggers)}, {"resolveProvider", false}};

    return JsonObject{{"capabilities", std::move(capabilities)},
                      {"serverInfo", JsonObject{{"name", "gti_lsp"},
                                                {"version", GTI_VERSION}}}};
  }

  // Must run under stateMutex. A generation change makes every older row
  // unreachable and erases the learned digest. Obsolete rows remain subject
  // to the cache's global LRU instead of destroying ASTs on the protocol
  // thread while the editor is sending a change.
  void invalidateFrontendSourceLocked(std::string_view canonicalPath,
                                      bool documentEdit = false) {
    if (!documentEdit || canonicalPath != completionEntryPath)
      ++completionInputGeneration;
    ++includeDiscoveryGeneration;
    frontendSnapshots.invalidate(canonicalPath);
  }

  static bool holdsText(const std::filesystem::path &path,
                        std::string_view text) {
    std::ifstream file(path, std::ios::binary);
    return file &&
           std::string(std::istreambuf_iterator<char>(file), {}) == text;
  }

  // Macros built from text that is not on disk are not saved: each pause while
  // someone types in a macro would leave tens of megabytes nothing reads
  // again, and push out what `gti` and later sessions do use. Completion,
  // preamble and audit work all run macros, so one switch covers them.
  void noteSavedLocked(const std::string &uri, bool saved) {
    if (saved)
      unsavedDocuments.erase(uri);
    else
      unsavedDocuments.insert(uri);
    lang::driver::worker::allowSaving(unsavedDocuments.empty());
  }

  void didOpen(const JsonValue *params) {
    const JsonValue *document = member(params, "textDocument");
    const std::string clientUri = stringMember(document, "uri");
    if (clientUri.empty()) {
      return;
    }
    const std::string uri = documentKeyFromUri(clientUri);
    const auto openedPath = filePathFromUri(uri);
    const auto savedHeader =
        openedPath ? savedModuleHeaderDigest(*openedPath) : std::nullopt;
    const bool saved =
        openedPath && holdsText(*openedPath, stringMember(document, "text"));
    std::vector<AnalysisRequest> requests;
    {
      const std::lock_guard lock(stateMutex);
      if (openedPath)
        noteSavedLocked(uri, saved);
      clientUris[uri] = clientUri;
      openClientUris[uri].insert(clientUri);
      const bool alreadyOpen = documents.contains(uri);
      if (!alreadyOpen && openedPath && openedPath->extension() == ".gti")
        savedModuleHeaders.emplace(uri, savedHeader);
      documents[uri] = stringMember(document, "text");
      if (const std::optional<std::filesystem::path> path =
              filePathFromUri(uri)) {
        const std::string canonical = canonicalPath(*path).string();
        invalidateFrontendSourceLocked(canonical);
      }
      const std::optional<std::int64_t> version =
          integerMember(document, "version");
      if (version) {
        documentVersions[uri] = *version;
      }
      semanticTokenCache.erase(uri);
      ++contentGenerations[uri];
      requests.push_back(makeAnalysisRequestLocked(
          uri, version, advanceAnalysisGenerationLocked(uri),
          AnalysisTrigger::Opened));
      // Dependants read this file from disk while it was closed. Only those
      // whose text differs from the opened overlay need analysing again.
      invalidateDependentsLocked(
          uri, requests,
          alreadyOpen ? std::nullopt
                      : std::optional<std::uint64_t>(
                            lang::sourceTextDigest(documents[uri])));
    }
    rejectPendingSemanticRequests(requests, -32801, "Content modified");
    scheduleAnalyses(std::move(requests));
  }

  void didChange(const JsonValue *params) {
    const std::string clientUri =
        stringMember(member(params, "textDocument"), "uri");
    const JsonValue *changes = member(params, "contentChanges");
    const JsonArray *contentChanges =
        changes != nullptr ? changes->getAsArray() : nullptr;
    if (clientUri.empty() || contentChanges == nullptr) {
      return;
    }
    const std::string uri = documentKeyFromUri(clientUri);

    if (!contentChanges->empty()) {
      const std::string source = stringMember(&contentChanges->back(), "text");
      const std::optional<std::int64_t> version =
          integerMember(member(params, "textDocument"), "version");
      std::vector<AnalysisRequest> requests;
      {
        const std::lock_guard lock(stateMutex);
        // Full-sync notifications may arrive late. Never replace a newer
        // document or invalidate its snapshot for an equal/older version.
        if (version) {
          const auto current = documentVersions.find(uri);
          if (current != documentVersions.end() && *version <= current->second)
            return;
        }
        clientUris[uri] = clientUri;
        openClientUris[uri].insert(clientUri);
        const auto before = documents.find(uri);
        std::optional<lang::EditedLookupRange> editedRange;
        std::optional<lang::Diagnostic> priorLookup;
        bool appliedPublishedFix = false;
        bool singleLineProgressiveEdit = false;
        const auto prior = diagnosticsByRoot.find(uri);
        if (before != documents.end() &&
            (progressiveOpenDiagnostics ||
             (prior != diagnosticsByRoot.end() && !prior->second.empty()))) {
          const auto &old = before->second;
          const auto first = static_cast<std::size_t>(
              std::ranges::mismatch(old, source).in2 - source.begin());
          std::size_t end = source.size(), oldEnd = old.size();
          while (first < end && first < oldEnd &&
                 source[end - 1] == old[oldEnd - 1]) {
            --end;
            --oldEnd;
          }
          if (end != first || oldEnd != first) {
            if (progressiveOpenDiagnostics) {
              editedRange.emplace(first, end);
              // Keep bulk changes on the ordinary debounce so a following
              // formatting request can run before diagnostic recovery.
              const auto singleLine = [first](std::string_view text,
                                              std::size_t limit) {
                return text.substr(first, limit - first)
                           .find_first_of("\r\n") == std::string_view::npos;
              };
              singleLineProgressiveEdit =
                  singleLine(old, oldEnd) && singleLine(source, end);
            }
            if (prior != diagnosticsByRoot.end()) {
              for (const auto &d : prior->second) {
                const auto &span = d.diagnostic.primary;
                if (!appliedPublishedFix)
                  appliedPublishedFix =
                      std::ranges::any_of(d.fixes, [&](const auto &fix) {
                        if (fix.uri != uri)
                          return false;
                        const auto &span = fix.fix.span;
                        if (span.start > first || oldEnd > span.end ||
                            span.end > old.size())
                          return false;
                        const auto replacement =
                            std::string_view(source).substr(
                                span.start,
                                end - span.start + (span.end - oldEnd));
                        return replacement == fix.fix.replacement &&
                               *fix.source == old;
                      });
                if (progressiveOpenDiagnostics && !priorLookup &&
                    (d.provisionalLookup || d.diagnostic.localNameRepair) &&
                    d.uri == uri && span.start <= first && oldEnd <= span.end &&
                    *d.source == old) {
                  editedRange.emplace(span.start, span.end - oldEnd + end,
                                      true);
                  priorLookup = d.diagnostic;
                  if (!d.provisionalLookup && d.diagnostic.localNameRepair &&
                      d.diagnostic.related.size() == 1 && d.fixes.size() == 1 &&
                      d.fixes.front().fix.span == span &&
                      std::string_view(source).substr(
                          span.start, editedRange->end - span.start) ==
                          d.fixes.front().fix.replacement)
                    editedRange->requiredLocal =
                        d.diagnostic.related.front().span;
                }
                if (appliedPublishedFix &&
                    (!progressiveOpenDiagnostics || priorLookup))
                  break;
              }
            }
          }
        }
        documents[uri] = source;
        if (const std::optional<std::filesystem::path> path =
                filePathFromUri(uri)) {
          noteSavedLocked(uri, false);
          const std::string canonical = canonicalPath(*path).string();
          invalidateFrontendSourceLocked(canonical, true);
        }
        if (version) {
          documentVersions[uri] = *version;
        }
        semanticTokenCache.erase(uri);
        ++contentGenerations[uri];
        requests.push_back(makeAnalysisRequestLocked(
            uri, version, advanceAnalysisGenerationLocked(uri, source),
            AnalysisTrigger::DocumentChanged));
        requests.back().appliedPublishedFix = appliedPublishedFix;
        requests.back().singleLineProgressiveEdit = singleLineProgressiveEdit;
        requests.back().editedRange = editedRange;
        requests.back().priorLookup = std::move(priorLookup);
        invalidateDependentsLocked(uri, requests);
      }
      // Nothing is published here. The client keeps the diagnostics it has
      // until a newer result replaces them, exactly as it keeps its semantic
      // tokens; publishing an edit-time subset made every diagnostic in the
      // file vanish and reappear on each keystroke.
      rejectPendingSemanticRequests(requests, -32801, "Content modified");
      scheduleAnalyses(std::move(requests));
    }
  }

  void didSave(const JsonValue *params) {
    // Full synchronization already schedules analysis for every changed
    // version. Repeating it here blocks later requests and republishes the
    // same diagnostics during format-on-save. Saving is a natural settling
    // point, though, so a waiting raw-pointer audit of the saved document
    // skips the rest of its quiet period.
    const std::string uri =
        documentKeyFromUri(stringMember(member(params, "textDocument"), "uri"));
    const auto path = filePathFromUri(uri);
    const auto savedHeader =
        path ? savedModuleHeaderDigest(*path) : std::nullopt;
    bool woken = false;
    std::vector<AnalysisRequest> requests;
    {
      const std::lock_guard lock(stateMutex);
      noteSavedLocked(uri, true);
      if (const auto pending = pendingAudits.find(uri);
          pending != pendingAudits.end()) {
        pending->second.readyAt = SteadyClock::now();
        woken = true;
      }
      if (const auto found = savedModuleHeaders.find(uri);
          found != savedModuleHeaders.end() && found->second != savedHeader) {
        found->second = savedHeader;
        invalidateProjectSnapshotsLocked(requests);
      }
    }
    rejectPendingSemanticRequests(requests, -32801, "Content modified");
    scheduleAnalyses(std::move(requests));
    if (woken) {
      auditCondition.notify_all();
    }
  }

  void didClose(const JsonValue *params) {
    std::unique_lock publicationLock(analysisPublicationMutex);
    const std::string clientUri =
        stringMember(member(params, "textDocument"), "uri");
    if (clientUri.empty()) {
      return;
    }
    const std::string uri = documentKeyFromUri(clientUri);
    {
      const std::lock_guard lock(stateMutex);
      const auto aliases = openClientUris.find(uri);
      if (aliases != openClientUris.end()) {
        aliases->second.erase(clientUri);
        if (!aliases->second.empty()) {
          if (clientUris[uri] == clientUri) {
            clientUris[uri] = *aliases->second.begin();
          }
          return;
        }
        openClientUris.erase(aliases);
      }
    }
    std::vector<DiagnosticPublication> publications;
    std::vector<AnalysisRequest> requests;
    {
      const std::lock_guard lock(stateMutex);
      noteSavedLocked(uri, true);
      std::unordered_set<std::string> affected{uri};
      if (const auto found = diagnosticsByRoot.find(uri);
          found != diagnosticsByRoot.end()) {
        for (const LspDiagnostic &diagnostic : found->second) {
          affected.insert(diagnostic.uri);
        }
      }
      if (const auto found = auditDiagnosticsByRoot.find(uri);
          found != auditDiagnosticsByRoot.end()) {
        for (const LspDiagnostic &diagnostic : found->second.diagnostics) {
          affected.insert(diagnostic.uri);
        }
        auditDiagnosticsByRoot.erase(found);
      }
      pendingAudits.erase(uri);
      documents.erase(uri);
      savedModuleHeaders.erase(uri);
      if (const std::optional<std::filesystem::path> path =
              filePathFromUri(uri)) {
        const std::string canonical = canonicalPath(*path).string();
        invalidateFrontendSourceLocked(canonical);
      }
      documentVersions.erase(uri);
      semanticTokenCache.erase(uri);
      advanceAnalysisGenerationLocked(uri);
      analysisSnapshots.erase(uri);
      if (bodyBaseline && bodyBaseline->uri == uri)
        forgetBodyBaselineLocked();
      diagnosticsByRoot.erase(uri);
      dependenciesByRoot.erase(uri);
      dependencyRootDigests.erase(uri);
      lastValidDependenciesByRoot.erase(uri);
      pendingAnalyses.erase(uri);
      ++contentGenerations[uri];
      invalidateDependentsLocked(uri, requests);
      // The closed root's diagnostics leave every file they touched now;
      // dependants keep theirs until their own re-analysis replaces them.
      publications = publicationsForLocked(affected);
      clientUris.erase(uri);
    }
    rejectPendingSemanticRequests(uri, -32801, "Content modified");
    rejectPendingSemanticRequests(requests, -32801, "Content modified");
    publish(std::move(publications));
    publicationLock.unlock();
    scheduleAnalyses(std::move(requests));
    analysisCondition.notify_all();
  }

  void didChangeWatchedFiles(const JsonValue *params) {
    const JsonValue *changes = member(params, "changes");
    const JsonArray *changedFiles =
        changes != nullptr ? changes->getAsArray() : nullptr;
    if (changedFiles == nullptr) {
      return;
    }

    std::vector<AnalysisRequest> requests;
    {
      const std::lock_guard lock(stateMutex);
      bool projectModelChanged = false;
      std::unordered_set<std::string> seenNotifications;
      std::vector<std::pair<std::string, std::string>> dependencyChanges;
      for (const JsonValue &change : *changedFiles) {
        const std::string clientUri = stringMember(&change, "uri");
        if (clientUri.empty() || !seenNotifications.insert(clientUri).second) {
          continue;
        }
        const std::string uri = documentKeyFromUri(clientUri);
        const std::optional<std::filesystem::path> changedPath =
            filePathFromUri(clientUri);
        if (changedPath && changedPath->extension() == ".gti")
          // Saved declarations and file creation/removal can change the
          // discovered module map, even without a prior dependency edge.
          projectModelChanged = true;
        if (changedPath && (changedPath->filename() == "gti.toml" ||
                            changedPath->filename() == "gti.lock" ||
                            changedPath->filename() == "module-map.json")) {
          projectModelChanged = true;
          continue;
        }
        const std::string authoredUri =
            changedPath ? authoredFileUriFromPath(*changedPath) : uri;
        // An open target's buffer still owns its text, but a different
        // authored symlink path may have changed which target it denotes.
        const bool dirty = documents.contains(uri);
        if (dirty && authoredUri == uri)
          continue;
        if (changedPath) {
          if (!dirty)
            invalidateFrontendSourceLocked(
                canonicalPath(*changedPath).string());
          if (authoredUri != uri)
            invalidateFrontendSourceLocked(
                changedPath->lexically_normal().string());
        }
        if (!projectModelChanged)
          dependencyChanges.emplace_back(dirty ? authoredUri : uri,
                                         authoredUri);
      }
      if (projectModelChanged) {
        invalidateProjectSnapshotsLocked(requests);
      } else {
        std::unordered_set<std::string> affectedRoots;
        for (const auto &[uri, authoredUri] : dependencyChanges)
          forEachDependentLocked(
              uri, std::nullopt, authoredUri,
              [&](const auto &root) { affectedRoots.insert(root); });
        for (const auto &root : affectedRoots)
          invalidateDependencyRootLocked(root, requests);
      }
    }
    rejectPendingSemanticRequests(requests, -32801, "Content modified");
    scheduleAnalyses(std::move(requests));
  }

  void
  invalidateProjectSnapshotsLocked(std::vector<AnalysisRequest> &requests) {
    requests.clear();
    ++completionInputGeneration;
    ++includeDiscoveryGeneration;
    frontendSnapshots.invalidateIncludeDiscovery();
    if (documents.empty())
      return;
    const auto inputs = captureAnalysisInputsLocked();
    for (const auto &[uri, source] : documents) {
      (void)source;
      // The token cache stays: publication compares the new tokens with it
      // and asks for a refresh only when the project change altered them.
      const auto version = documentVersions.find(uri);
      requests.push_back(makeAnalysisRequestLocked(
          uri,
          version == documentVersions.end()
              ? std::nullopt
              : std::optional<std::int64_t>(version->second),
          advanceAnalysisGenerationLocked(uri), AnalysisTrigger::ProjectChanged,
          inputs));
    }
  }

  void didChangeConfiguration(const JsonValue *params) {
    const JsonValue *settings = member(params, "settings");
    const JsonValue *gti = member(settings, "gti");
    if (gti == nullptr) {
      return;
    }
    if (gti->getAsObject() == nullptr) {
      reportConfigurationError("GTI settings must be an object.");
      return;
    }
    updateProjectSelection(member(gti, "profile"), member(gti, "environment"));
  }

  void reportConfigurationError(std::string message) {
    sendJson(JsonObject{
        {"jsonrpc", "2.0"},
        {"method", "window/showMessage"},
        {"params", JsonObject{{"type", 1}, {"message", std::move(message)}}}});
  }

  void updateProjectSelection(const JsonValue *value,
                              const JsonValue *environment) {
    std::optional<std::string> preset;
    if (environment && environment->kind() != JsonValue::Null) {
      const auto name = environment->getAsString();
      if (!name || !lang::driver::isPortableProjectName(*name)) {
        reportConfigurationError(
            "gti.environment must be a preset name or null.");
        return;
      }
      preset = name->str();
    }
    std::optional<std::string> selected;
    if (value != nullptr && value->kind() != JsonValue::Null) {
      const auto name = value->getAsString();
      if (!name || !lang::driver::isPortableProjectName(*name)) {
        reportConfigurationError(
            "gti.profile must be null or a portable build profile name "
            "(for example, 'dev' or 'release'). The previous selection is "
            "unchanged.");
        return;
      }
      selected = name->str();
    }
    std::vector<AnalysisRequest> requests;
    {
      const std::lock_guard lock(stateMutex);
      if (selected == projectProfile && preset == projectEnvironment) {
        return;
      }
      projectProfile = std::move(selected);
      projectEnvironment = std::move(preset);
      invalidateProjectSnapshotsLocked(requests);
    }
    rejectPendingSemanticRequests(requests, -32801, "Content modified");
    scheduleAnalyses(std::move(requests));
  }

  void registerWatchedFiles() {
    if (!watchedFilesDynamicRegistration) {
      return;
    }

    JsonArray watchers;
    watchers.push_back(JsonObject{{"globPattern", "**/*.gti"}});
    watchers.push_back(JsonObject{{"globPattern", "**/gti.toml"}});
    watchers.push_back(JsonObject{{"globPattern", "**/gti.lock"}});
    watchers.push_back(JsonObject{{"globPattern", "**/module-map.json"}});
    watchers.push_back(JsonObject{
        {"globPattern",
         (standardLibrary.root / "module-map.json").generic_string()}});
    registerFilePatterns("gti-source-watcher", std::move(watchers));
  }

  void registerFilePatterns(std::string id, JsonArray watchers) {
    JsonArray registrations;
    registrations.push_back(JsonObject{
        {"id", std::move(id)},
        {"method", "workspace/didChangeWatchedFiles"},
        {"registerOptions", JsonObject{{"watchers", std::move(watchers)}}}});
    sendJson(JsonObject{
        {"jsonrpc", "2.0"},
        {"id", nextServerRequestId.fetch_add(1)},
        {"method", "client/registerCapability"},
        {"params", JsonObject{{"registrations", std::move(registrations)}}}});
  }

  void semanticTokens(const JsonValue *id, const JsonValue *params) {
    const std::string uri =
        documentKeyFromUri(stringMember(member(params, "textDocument"), "uri"));
    std::string source;
    std::uint64_t generation = 0;
    std::optional<std::vector<SemanticToken>> cached;
    AnalysisSnapshot snapshot;
    bool hasCurrentSnapshot = false;
    bool queued = false;
    {
      const std::lock_guard lock(stateMutex);
      if (const auto document = documents.find(uri);
          document != documents.end()) {
        source = document->second;
      }
      if (const auto current = analysisGenerations.find(uri);
          current != analysisGenerations.end()) {
        generation = current->second;
      }
      if (const auto found = semanticTokenCache.find(uri);
          found != semanticTokenCache.end() &&
          found->second.generation == generation) {
        cached = found->second.tokens;
      }
      const auto currentSnapshot = analysisSnapshots.find(uri);
      if (currentSnapshot != analysisSnapshots.end() &&
          currentSnapshot->second.generation == generation &&
          currentSnapshot->second.frontend != nullptr) {
        currentSnapshot->second.lastUse = ++snapshotUse;
        snapshot = currentSnapshot->second;
        hasCurrentSnapshot = true;
      } else if (!cached && id != nullptr && documents.contains(uri)) {
        restoreEvictedSnapshotLocked(uri);
        pendingSemanticRequests.push_back(
            {.id = *id,
             .params =
                 params != nullptr ? JsonValue(*params) : JsonValue(nullptr),
             .idKey = requestIdKey(id),
             .uri = uri,
             .generation = generation,
             .kind = SemanticRequestKind::Tokens});
        queued = true;
      }
    }
    if (queued) {
      // A waiting request ends the document's update debounce.
      analysisCondition.notify_all();
      return;
    }

    lang::SourceUnitId sourceUnit = 0;
    const lang::FrontendResult *frontend = nullptr;
    if (hasCurrentSnapshot) {
      sourceUnit =
          snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
      frontend = snapshot.frontend.get();
    }
    std::vector<SemanticToken> tokens =
        cached ? std::move(*cached)
               : collectSemanticTokens(source, frontend, sourceUnit);
    if (!cached && !uri.empty()) {
      const std::lock_guard lock(stateMutex);
      const auto current = analysisGenerations.find(uri);
      if (current != analysisGenerations.end() &&
          current->second == generation && documents.contains(uri)) {
        semanticTokenCache[uri] = {
            .generation = generation,
            .tokens = tokens,
        };
      }
    }
    sendJson(response(id, semanticTokensJson(tokens)));
  }

  void respondHover(const JsonValue *id, Position position,
                    const AnalysisSnapshot &snapshot) {
    const auto &positions = snapshot.hoverSource->positions;
    const std::optional<std::size_t> byteOffset =
        positions.byteOffset(position);
    if (!byteOffset) {
      sendJson(response(id, nullptr));
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    auto info = lang::LanguageQueries().hover(*snapshot.frontend, sourceUnit,
                                              *byteOffset);
    const auto &graph = snapshot.frontend->sourceGraph;
    const auto location =
        graph.selectedEnvironment().empty()
            ? std::nullopt
            : lang::LanguageQueries().definition(*snapshot.frontend, sourceUnit,
                                                 *byteOffset);
    const auto *unit = graph.findUnit(
        location ? graph.sourceUnitForPath(location->target.source)
                 : sourceUnit);
    if (unit && (!location || !location->generated)) {
      for (const auto &decl : unit->environmentDeclarations) {
        if (decl.roles.empty() || decl.restriction.source.empty())
          continue;
        const auto offset = location ? location->target.start : *byteOffset;
        if (offset < decl.declaration.start || offset >= decl.declaration.end)
          continue;
        if (!info && !location)
          info = lang::HoverInfo{.range = decl.declaration,
                                 .signature = decl.signature};
        if (info) {
          std::string note = "Environment";
          for (const auto &role : decl.roles)
            note += " " + role;
          if (!decl.available)
            note += " (inactive)";
          info->notes.push_back(std::move(note));
        }
        break;
      }
    }
    if (!info) {
      sendJson(response(id, nullptr));
      return;
    }

    sendHover(id, positions, *info);
  }

  void sendHover(const JsonValue *id, const SourcePositionIndex &source,
                 const lang::HoverInfo &hover) {
    std::string value = markdownHover ? "```gti\n" + hover.signature + "\n```"
                                      : hover.signature;
    if (hover.documentationMarkdown) {
      value += "\n\n" + *hover.documentationMarkdown;
    }
    for (const std::string &note : hover.notes) {
      value += markdownHover ? "\n\n*" + note + "*" : "\n\n" + note;
    }

    sendJson(response(
        id, JsonObject{
                {"contents",
                 JsonObject{{"kind", markdownHover ? "markdown" : "plaintext"},
                            {"value", value}}},
                {"range", rangeJson(source, hover.range.start,
                                    hover.range.end - hover.range.start)}}));
  }

  // Shared snapshot acquisition for semantic requests: answer from the
  // current-generation snapshot, or queue the request until analysis
  // publishes one for the document's current generation.
  std::optional<lang::HoverInfo>
  checkedHoverLocked(const std::string &uri, const JsonValue *params,
                     const std::string &source) const {
    const auto found = checkedDeclarations.find(uri);
    if (found == checkedDeclarations.end())
      return std::nullopt;
    const auto position = positionMember(member(params, "position"));
    if (!position)
      return std::nullopt;
    const auto offset = SourcePositionIndex(source).byteOffset(*position);
    if (!offset)
      return std::nullopt;
    const auto &checked = found->second;
    const auto after =
        std::upper_bound(checked.hovers.begin(), checked.hovers.end(), *offset,
                         [](std::size_t at, const lang::HoverInfo &hover) {
                           return at < hover.range.start;
                         });
    if (after == checked.hovers.begin())
      return std::nullopt;
    const auto &hover = *std::prev(after);
    if (*offset >= hover.range.end ||
        !sourceInputsCurrentLocked(checked.dependencies,
                                   checked.documentGenerations, checked.inputs))
      return std::nullopt;
    return hover;
  }

  struct SnapshotAccess {
    std::optional<lang::HoverInfo> earlyHover;
    std::string source;
    AnalysisSnapshot snapshot;
    bool current = false;
    bool queued = false;
  };

  SnapshotAccess acquireSnapshotOrQueue(const JsonValue *id,
                                        const JsonValue *params,
                                        const std::string &uri,
                                        SemanticRequestKind kind) {
    SnapshotAccess access;
    {
      const std::lock_guard lock(stateMutex);
      const auto document = documents.find(uri);
      const auto generation = analysisGenerations.find(uri);
      const auto snapshot = analysisSnapshots.find(uri);
      if (document != documents.end() &&
          generation != analysisGenerations.end() &&
          snapshot != analysisSnapshots.end() &&
          snapshot->second.generation == generation->second &&
          snapshot->second.frontend != nullptr) {
        if (kind == SemanticRequestKind::Hover)
          snapshot->second.indexHoverSource(document->second);
        else
          access.source = document->second;
        snapshot->second.lastUse = ++snapshotUse;
        access.snapshot = snapshot->second;
        access.current = true;
      } else if (id != nullptr && document != documents.end() &&
                 generation != analysisGenerations.end()) {
        if (kind == SemanticRequestKind::Hover) {
          access.earlyHover = checkedHoverLocked(uri, params, document->second);
          if (access.earlyHover) {
            access.source = document->second;
            return access;
          }
        }
        restoreEvictedSnapshotLocked(uri);
        pendingSemanticRequests.push_back({.id = *id,
                                           .params = params != nullptr
                                                         ? JsonValue(*params)
                                                         : JsonValue(nullptr),
                                           .idKey = requestIdKey(id),
                                           .uri = uri,
                                           .generation = generation->second,
                                           .kind = kind});
        access.queued = true;
      }
    }
    if (access.queued) {
      // A waiting request ends the document's update debounce.
      analysisCondition.notify_all();
    }
    return access;
  }

  void hover(const JsonValue *id, const JsonValue *params) {
    const std::string uri =
        documentKeyFromUri(stringMember(member(params, "textDocument"), "uri"));
    const std::optional<Position> position =
        positionMember(member(params, "position"));
    if (!position) {
      sendJson(response(id, nullptr));
      return;
    }
    const SnapshotAccess access =
        acquireSnapshotOrQueue(id, params, uri, SemanticRequestKind::Hover);
    if (access.earlyHover) {
      sendHover(id, SourcePositionIndex(access.source), *access.earlyHover);
      return;
    }
    if (!access.current) {
      if (!access.queued) {
        sendJson(response(id, nullptr));
      }
      return;
    }

    respondHover(id, *position, access.snapshot);
  }

  void respondDefinition(const JsonValue *id, std::string_view uri,
                         Position position, std::string source,
                         const AnalysisSnapshot &snapshot) {
    const std::optional<std::size_t> byteOffset =
        SourcePositionIndex(source).byteOffset(position);
    if (!byteOffset) {
      sendJson(response(id, nullptr));
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    auto info = lang::LanguageQueries().definition(*snapshot.frontend,
                                                   sourceUnit, *byteOffset);
    if (const auto *unit =
            snapshot.frontend->sourceGraph.findUnit(sourceUnit)) {
      for (const auto &decl : unit->environmentDeclarations) {
        if (!decl.roles.empty() && !decl.restriction.source.empty() &&
            *byteOffset >= decl.declaration.start &&
            *byteOffset < decl.declaration.end) {
          info = lang::DefinitionInfo{.origin = decl.declaration,
                                      .target = decl.restriction};
          break;
        }
      }
    }
    if (!info) {
      sendJson(response(id, nullptr));
      return;
    }

    const std::string targetSource = sourceForSpan(
        info->target, snapshot.frontend->sources, snapshot.rootPath, source);
    if (targetSource.empty()) {
      sendJson(response(id, nullptr));
      return;
    }
    std::string targetUri =
        uriForSource(info->target.source, snapshot.rootPath, uri);
    {
      const std::lock_guard lock(stateMutex);
      if (const auto preferred = clientUris.find(targetUri);
          preferred != clientUris.end()) {
        targetUri = preferred->second;
      }
    }
    sendJson(response(
        id, JsonObject{
                {"uri", targetUri},
                {"range", rangeJson(targetSource, info->target.start,
                                    info->target.end - info->target.start)}}));
  }

  void definition(const JsonValue *id, const JsonValue *params) {
    const std::string uri =
        documentKeyFromUri(stringMember(member(params, "textDocument"), "uri"));
    const std::optional<Position> position =
        positionMember(member(params, "position"));
    if (!position) {
      sendJson(response(id, nullptr));
      return;
    }

    const SnapshotAccess access = acquireSnapshotOrQueue(
        id, params, uri, SemanticRequestKind::Definition);
    if (!access.current) {
      if (!access.queued) {
        sendJson(response(id, nullptr));
      }
      return;
    }

    respondDefinition(id, uri, *position, access.source, access.snapshot);
  }

  void semanticFeature(const JsonValue *id, const JsonValue *params,
                       SemanticRequestKind kind) {
    const std::string uri =
        documentKeyFromUri(stringMember(member(params, "textDocument"), "uri"));
    const SnapshotAccess access = acquireSnapshotOrQueue(id, params, uri, kind);
    if (!access.current) {
      if (!access.queued) {
        sendJson(response(id, nullptr));
      }
      return;
    }
    respondSemanticFeature(kind, id, params, uri, access.source,
                           access.snapshot);
  }

  void respondSemanticFeature(SemanticRequestKind kind, const JsonValue *id,
                              const JsonValue *params, const std::string &uri,
                              const std::string &source,
                              const AnalysisSnapshot &snapshot) {
    if (kind == SemanticRequestKind::DocumentSymbols) {
      respondDocumentSymbols(id, uri, source, snapshot);
      return;
    }
    const std::optional<Position> position =
        positionMember(member(params, "position"));
    if (!position) {
      sendJson(response(id, nullptr));
      return;
    }
    switch (kind) {
    case SemanticRequestKind::References:
      respondReferences(
          id, uri, *position, source, snapshot,
          boolMember(member(params, "context"), "includeDeclaration", false));
      break;
    case SemanticRequestKind::Highlights:
      respondHighlights(id, *position, source, snapshot);
      break;
    case SemanticRequestKind::PrepareRename:
      respondPrepareRename(id, *position, source, snapshot);
      break;
    case SemanticRequestKind::Rename:
      respondRename(id, uri, *position, source, snapshot,
                    stringMember(params, "newName"));
      break;
    case SemanticRequestKind::SignatureHelp:
      respondSignatureHelp(id, *position, source, snapshot);
      break;
    case SemanticRequestKind::MacroExpansion:
      respondMacroExpansion(id, params, uri, *position, source, snapshot);
      break;
    default:
      sendJson(response(id, nullptr));
      break;
    }
  }

  void respondMacroExpansion(const JsonValue *id, const JsonValue *params,
                             const std::string &uri, Position position,
                             const std::string &source,
                             const AnalysisSnapshot &snapshot) {
    std::optional<std::int64_t> version;
    {
      const std::lock_guard lock(stateMutex);
      const auto current = analysisGenerations.find(uri);
      const auto foundVersion = documentVersions.find(uri);
      const auto requestedVersion =
          integerMember(member(params, "textDocument"), "version");
      if (foundVersion != documentVersions.end())
        version = foundVersion->second;
      if (current == analysisGenerations.end() ||
          current->second != snapshot.generation || !documents.contains(uri) ||
          (requestedVersion && requestedVersion != version)) {
        sendJson(errorResponse(id, -32801, "Content modified"));
        return;
      }
    }
    const auto offset = SourcePositionIndex(source).byteOffset(position);
    if (!offset) {
      sendJson(response(id, nullptr));
      return;
    }
    const auto sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    const auto info = lang::LanguageQueries().macroExpansion(
        *snapshot.frontend, sourceUnit, *offset);
    if (!info) {
      sendJson(response(id, nullptr));
      return;
    }
    const std::string declarationSource =
        sourceForSpan(info->declaration, snapshot.frontend->sources,
                      snapshot.rootPath, source);
    sendJson(response(
        id,
        JsonObject{
            {"uri", uri},
            {"version", version ? JsonValue(*version) : JsonValue(nullptr)},
            {"range", rangeJson(source, info->invocation.start,
                                info->invocation.end - info->invocation.start)},
            {"declaration",
             JsonObject{
                 {"uri", uriForSource(info->declaration.source,
                                      snapshot.rootPath, uri)},
                 {"range",
                  rangeJson(declarationSource, info->declaration.start,
                            info->declaration.end - info->declaration.start)}}},
            {"languageId", "gti"},
            {"readOnly", true},
            {"text", info->text},
            {"truncated", info->truncated}}));
  }

  void respondSignatureHelp(const JsonValue *id, Position position,
                            const std::string &source,
                            const AnalysisSnapshot &snapshot) {
    const std::optional<std::size_t> byteOffset =
        SourcePositionIndex(source).byteOffset(position);
    if (!byteOffset) {
      sendJson(response(id, nullptr));
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    const std::optional<lang::SignatureHelpInfo> info =
        lang::LanguageQueries().signatureHelp(*snapshot.frontend, sourceUnit,
                                              *byteOffset);
    if (!info) {
      sendJson(response(id, nullptr));
      return;
    }
    JsonArray parameters;
    parameters.reserve(info->parameterLabels.size());
    for (const std::string &label : info->parameterLabels) {
      parameters.push_back(JsonObject{{"label", label}});
    }
    JsonObject signature{{"label", info->label},
                         {"parameters", std::move(parameters)}};
    if (info->documentationMarkdown) {
      signature["documentation"] = documentationJson(
          *info->documentationMarkdown, markdownSignatureDocumentation);
    }
    JsonArray signatures;
    signatures.push_back(std::move(signature));
    sendJson(response(
        id, JsonObject{{"signatures", std::move(signatures)},
                       {"activeSignature", 0},
                       {"activeParameter",
                        static_cast<std::int64_t>(info->activeParameter)}}));
  }

  // A symbol can have hundreds of occurrences. Borrow the snapshot's text
  // and index each referenced file once for the entire response.
  struct ReferenceSources {
    struct File {
      std::string uri;
      SourcePositionIndex positions;
      std::optional<std::string> clientUri;
    };

    const AnalysisSnapshot &snapshot;
    std::string_view rootUri;
    std::string_view rootText;
    std::unordered_map<std::string, File> files;

    File *find(const std::string &path) {
      if (const auto found = files.find(path); found != files.end())
        return &found->second;
      std::string_view text;
      if (const auto *source = snapshot.frontend->sources.find(path))
        text = *source;
      else if (path.empty() || path == snapshot.rootPath)
        text = rootText;
      if (text.empty())
        return nullptr;
      return &files
                  .emplace(path,
                           File{uriForSource(path, snapshot.rootPath, rootUri),
                                SourcePositionIndex(text), std::nullopt})
                  .first->second;
    }
  };

  static JsonValue referenceRange(const SourcePositionIndex &positions,
                                  const lang::SourceSpan &span) {
    return JsonObject{{"start", positionJson(positions.at(span.start))},
                      {"end", positionJson(positions.at(span.end))}};
  }

  void respondReferences(const JsonValue *id, std::string_view uri,
                         Position position, const std::string &source,
                         const AnalysisSnapshot &snapshot,
                         bool includeDeclaration) {
    const std::optional<std::size_t> byteOffset =
        SourcePositionIndex(source).byteOffset(position);
    if (!byteOffset) {
      sendJson(response(id, nullptr));
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    const std::optional<lang::ReferencesInfo> info =
        lang::LanguageQueries().references(*snapshot.frontend, sourceUnit,
                                           *byteOffset, includeDeclaration);
    if (!info) {
      sendJson(response(id, nullptr));
      return;
    }
    ReferenceSources sources{snapshot, uri, source, {}};
    JsonArray locations;
    locations.reserve(info->sites.size());
    for (const lang::ReferenceSite &site : info->sites) {
      auto *file = sources.find(site.span.source);
      if (!file)
        continue;
      if (!file->clientUri) {
        const std::lock_guard lock(stateMutex);
        file->clientUri = clientUriForKeyLocked(file->uri);
      }
      locations.push_back(
          JsonObject{{"uri", *file->clientUri},
                     {"range", referenceRange(file->positions, site.span)}});
    }
    sendJson(response(id, JsonValue(std::move(locations))));
  }

  void respondHighlights(const JsonValue *id, Position position,
                         const std::string &source,
                         const AnalysisSnapshot &snapshot) {
    const SourcePositionIndex positions(source);
    const std::optional<std::size_t> byteOffset =
        positions.byteOffset(position);
    if (!byteOffset) {
      sendJson(response(id, nullptr));
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    const std::optional<lang::ReferencesInfo> info =
        lang::LanguageQueries().references(*snapshot.frontend, sourceUnit,
                                           *byteOffset, true);
    if (!info) {
      sendJson(response(id, nullptr));
      return;
    }
    JsonArray highlights;
    for (const lang::ReferenceSite &site : info->sites) {
      if (!site.span.source.empty() && site.span.source != snapshot.rootPath) {
        continue;
      }
      highlights.push_back(JsonObject{
          {"range", referenceRange(positions, site.span)},
          {"kind",
           lang::hasRole(site.roles, lang::OccurrenceRole::Write) ? 3 : 2}});
    }
    sendJson(response(id, JsonValue(std::move(highlights))));
  }

  void respondPrepareRename(const JsonValue *id, Position position,
                            const std::string &source,
                            const AnalysisSnapshot &snapshot) {
    const std::optional<std::size_t> byteOffset =
        SourcePositionIndex(source).byteOffset(position);
    if (!byteOffset) {
      sendJson(response(id, nullptr));
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    const std::optional<lang::RenamePreparation> preparation =
        lang::LanguageQueries().prepareRename(*snapshot.frontend, sourceUnit,
                                              *byteOffset);
    if (!preparation) {
      sendJson(response(id, nullptr));
      return;
    }
    sendJson(response(
        id, JsonObject{{"range", rangeJson(source, preparation->origin.start,
                                           preparation->origin.end -
                                               preparation->origin.start)},
                       {"placeholder", preparation->placeholder}}));
  }

  void respondRename(const JsonValue *id, std::string_view uri,
                     Position position, const std::string &source,
                     const AnalysisSnapshot &snapshot,
                     const std::string &newName) {
    const std::optional<std::size_t> byteOffset =
        SourcePositionIndex(source).byteOffset(position);
    if (!byteOffset) {
      sendJson(errorResponse(id, -32602, "Invalid position"));
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    const lang::RenameOutcome outcome = lang::LanguageQueries().rename(
        *snapshot.frontend, sourceUnit, *byteOffset, newName);
    if (!outcome.edits) {
      sendJson(errorResponse(id, -32803,
                             outcome.failure.empty() ? "Rename failed."
                                                     : outcome.failure));
      return;
    }

    struct FileEdits {
      std::string clientUri;
      std::optional<std::int64_t> version;
      JsonArray edits;
    };
    ReferenceSources sources{snapshot, uri, source, {}};
    std::vector<std::string> order;
    std::unordered_map<std::string, FileEdits> byUri;
    for (const lang::SourceSpan &span : outcome.edits->spans) {
      const auto *file = sources.find(span.source);
      if (!file) {
        sendJson(errorResponse(id, -32803,
                               "Rename coverage is incomplete in this "
                               "snapshot."));
        return;
      }
      const std::string &targetKey = file->uri;
      auto entry = byUri.find(targetKey);
      if (entry == byUri.end()) {
        entry = byUri.emplace(targetKey, FileEdits{}).first;
        order.push_back(targetKey);
      }
      entry->second.edits.push_back(
          JsonObject{{"range", referenceRange(file->positions, span)},
                     {"newText", newName}});
    }
    {
      const std::lock_guard lock(stateMutex);
      for (const std::string &key : order) {
        FileEdits &entry = byUri.at(key);
        entry.clientUri = clientUriForKeyLocked(key);
        if (const auto version = documentVersions.find(key);
            version != documentVersions.end()) {
          entry.version = version->second;
        }
      }
    }

    if (workspaceDocumentChanges) {
      JsonArray documentChanges;
      for (const std::string &key : order) {
        FileEdits &entry = byUri.at(key);
        JsonObject textDocument{{"uri", entry.clientUri}};
        textDocument["version"] =
            entry.version ? JsonValue(*entry.version) : JsonValue(nullptr);
        documentChanges.push_back(
            JsonObject{{"textDocument", std::move(textDocument)},
                       {"edits", std::move(entry.edits)}});
      }
      sendJson(response(
          id, JsonObject{{"documentChanges", std::move(documentChanges)}}));
      return;
    }
    JsonObject changes;
    for (const std::string &key : order) {
      changes[byUri.at(key).clientUri] = std::move(byUri.at(key).edits);
    }
    sendJson(response(id, JsonObject{{"changes", std::move(changes)}}));
  }

  void respondDocumentSymbols(const JsonValue *id, const std::string &uri,
                              const std::string &source,
                              const AnalysisSnapshot &snapshot) {
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    const std::vector<lang::DocumentSymbolInfo> symbols =
        lang::LanguageQueries().documentSymbols(*snapshot.frontend, sourceUnit);
    if (hierarchicalDocumentSymbols) {
      sendJson(response(id, JsonValue(documentSymbolArray(
                                symbols, SourcePositionIndex(source)))));
      return;
    }
    std::string clientUri;
    {
      const std::lock_guard lock(stateMutex);
      clientUri = clientUriForKeyLocked(uri);
    }
    JsonArray flat;
    flattenDocumentSymbols(symbols, {}, clientUri, SourcePositionIndex(source),
                           flat);
    sendJson(response(id, JsonValue(std::move(flat))));
  }

  void completion(const JsonValue *id, const JsonValue *params) {
    if (id == nullptr) {
      return;
    }
    const std::string uri =
        documentKeyFromUri(stringMember(member(params, "textDocument"), "uri"));
    const std::optional<Position> position =
        positionMember(member(params, "position"));
    CompletionRequest request;
    bool validRequest = false;
    {
      const std::lock_guard lock(stateMutex);
      const auto document = documents.find(uri);
      const auto generation = analysisGenerations.find(uri);
      if (position && document != documents.end() &&
          generation != analysisGenerations.end()) {
        request.uri = uri;
        request.source = document->second;
        request.generation = generation->second;
        request.projectProfile = projectProfile;
        request.projectEnvironment = projectEnvironment;
        request.snippetSupport = completionSnippets;
        request.markdownDocumentation = markdownCompletionDocumentation;
        request.frontendSources = frontendSnapshots.capture();
        for (const auto &[documentUri, documentSource] : documents) {
          const std::optional<std::filesystem::path> path =
              filePathFromUri(documentUri);
          if (path) {
            const auto canonical = canonicalPath(*path).string();
            request.sourceOverrides[canonical] = documentSource;
            if (documentUri == uri) {
              if (canonical != completionEntryPath) {
                completionEntryPath = canonical;
                ++completionInputGeneration;
              }
              request.surroundingInputsGeneration = completionInputGeneration;
            }
            if (const auto current = contentGenerations.find(documentUri);
                current != contentGenerations.end())
              request.documentGenerations[documentUri] = current->second;
          }
        }
        validRequest = true;
      }
    }
    if (!validRequest) {
      sendJson(response(
          id, completionListJson({}, request.source, completionSnippets,
                                 markdownCompletionDocumentation)));
      return;
    }

    const std::optional<std::filesystem::path> filePath = filePathFromUri(uri);
    const std::optional<std::size_t> byteOffset =
        SourcePositionIndex(request.source).byteOffset(*position);
    if (!filePath || !byteOffset) {
      sendJson(response(
          id, completionListJson({}, request.source, completionSnippets,
                                 markdownCompletionDocumentation)));
      return;
    }
    request.id = *id;
    request.idKey = requestIdKey(id);
    request.entryPath = *filePath;
    request.byteOffset = *byteOffset;
    scheduleCompletion(std::move(request));
  }

  void codeActions(const JsonValue *id, const JsonValue *params) {
    if (id == nullptr) {
      return;
    }
    JsonArray actions;
    const std::string clientUri =
        stringMember(member(params, "textDocument"), "uri");
    const std::string uri = documentKeyFromUri(clientUri);
    const std::optional<LspRange> requestedRange =
        rangeMember(member(params, "range"));
    const JsonValue *context = member(params, "context");
    const JsonValue *requestedDiagnostics = member(context, "diagnostics");
    if (uri.empty() || !codeActionLiterals || !requestedRange ||
        !validRange(*requestedRange) || !contextAllowsQuickFix(context)) {
      sendJson(response(id, JsonValue(std::move(actions))));
      return;
    }

    std::vector<CodeActionCandidate> candidates;
    {
      const std::lock_guard lock(stateMutex);
      const auto document = documents.find(uri);
      const auto generation = analysisGenerations.find(uri);
      const auto snapshot = analysisSnapshots.find(uri);
      const bool fullCurrent =
          generation != analysisGenerations.end() &&
          snapshot != analysisSnapshots.end() &&
          snapshot->second.generation == generation->second &&
          (snapshot->second.frontend || snapshot->second.evicted);
      if (document != documents.end() &&
          generation != analysisGenerations.end()) {
        const auto currentRepair =
            uri + ":" + std::to_string(generation->second);
        std::unordered_set<std::string> seen;
        std::unordered_map<const RepairInputs *, bool> checkedInputs;
        for (const auto &[root, diagnostics] : diagnosticsByRoot) {
          const auto owner = analysisSnapshots.find(root);
          const auto ownerGeneration = analysisGenerations.find(root);
          const bool fullOwner =
              fullCurrent && owner != analysisSnapshots.end() &&
              (owner->second.frontend || owner->second.evicted) &&
              ownerGeneration != analysisGenerations.end() &&
              owner->second.generation == ownerGeneration->second;
          if (!fullOwner && root != uri)
            continue;
          for (const LspDiagnostic &diagnostic : diagnostics) {
            if (diagnostic.fixes.empty() || diagnostic.uri != uri ||
                !diagnosticIntersects(diagnostic, *requestedRange) ||
                *diagnostic.source != document->second ||
                !diagnosticRequested(diagnostic, requestedDiagnostics,
                                     codeActionLiterals, diagnosticData))
              continue;
            if (!fullOwner) {
              const auto *inputs = diagnostic.earlyRepairInputs.get();
              if (!inputs || diagnostic.repairSnapshot != currentRepair)
                continue;
              auto [it, inserted] = checkedInputs.try_emplace(inputs);
              if (inserted)
                it->second = sourceInputsCurrentLocked(
                    inputs->dependencies, inputs->documentGenerations,
                    inputs->sources);
              if (!it->second)
                continue;
            }
            for (auto group : repairGroups(diagnostic)) {
              if (!validRepairGroup(group))
                continue;
              const LspFixIt &fix = group.front();
              const bool machineApplicable =
                  fix.fix.applicability ==
                  lang::RepairApplicability::MachineApplicable;
              // Automatic triggers discover actions for lightbulbs; they do
              // not apply edits. Review alternatives remain discoverable but
              // cannot become preferred automatic-fix candidates below.
              const auto target = documents.find(fix.uri);
              if (target == documents.end() || target->second != *fix.source) {
                continue;
              }
              std::string key = diagnostic.diagnostic.code + '\n' +
                                diagnostic.diagnostic.message + '\n' + fix.uri;
              for (const auto &edit : group)
                key += '\n' + std::to_string(edit.fix.span.start) + ':' +
                       std::to_string(edit.fix.span.end) + ':' +
                       std::to_string(edit.fix.replacement.size()) + ':' +
                       edit.fix.replacement;
              if (!seen.insert(key).second) {
                continue;
              }
              const auto targetVersion = documentVersions.find(fix.uri);
              LspDiagnostic publishedDiagnostic = diagnostic;
              useClientUrisLocked(publishedDiagnostic);
              const bool preferred =
                  machineApplicable &&
                  std::all_of(group.begin(), group.end(), [](const auto &edit) {
                    return edit.fix.preferred;
                  });
              for (auto &edit : group)
                edit.uri = clientUriForKeyLocked(edit.uri);
              candidates.push_back(
                  {.diagnostic = std::move(publishedDiagnostic),
                   .fixes = std::move(group),
                   .version =
                       targetVersion == documentVersions.end()
                           ? std::nullopt
                           : std::optional<std::int64_t>(targetVersion->second),
                   .preferred = preferred});
            }
          }
        }
      }
    }

    for (const CodeActionCandidate &candidate : candidates) {
      actions.push_back(codeActionJson(
          candidate, workspaceDocumentChanges, diagnosticRelatedInformation,
          diagnosticData, preferredCodeActions, diagnosticUnnecessaryTag,
          diagnosticDeprecatedTag));
    }
    sendJson(response(id, JsonValue(std::move(actions))));
  }

  void documentFormatting(const JsonValue *id, const JsonValue *params) {
    JsonArray edits;
    const std::string clientUri =
        stringMember(member(params, "textDocument"), "uri");
    const std::string uri = documentKeyFromUri(clientUri);
    std::string source;
    {
      const std::lock_guard lock(stateMutex);
      if (const auto document = documents.find(uri);
          document != documents.end()) {
        source = document->second;
      }
    }
    if (source.empty()) {
      sendJson(response(id, JsonValue(std::move(edits))));
      return;
    }

    const JsonValue *formatOptions = member(params, "options");
    lang::FormatOptions options{
        .indentWidth =
            std::min<std::size_t>(sizeMember(formatOptions, "tabSize", 2), 16),
        .insertSpaces = boolMember(formatOptions, "insertSpaces", true),
    };
    if (const std::optional<std::filesystem::path> filePath =
            filePathFromUri(clientUri)) {
      lang::FormatConfigResult config =
          lang::driver::loadProjectFormatConfig(*filePath, std::move(options));
      options = std::move(config.options);
      for (const lang::FormatConfigIssue &issue : config.issues) {
        std::cerr << (config.configPath ? config.configPath->string()
                                        : std::string(".gti-format"))
                  << ':' << issue.line << ": " << issue.message << '\n';
      }
    }
    AnalysisSnapshot snapshot;
    {
      const std::lock_guard lock(stateMutex);
      const auto found = analysisSnapshots.find(uri);
      const auto current = analysisGenerations.find(uri);
      if (found != analysisSnapshots.end() &&
          current != analysisGenerations.end() &&
          found->second.generation == current->second &&
          documents.contains(uri) && documents.at(uri) == source)
        snapshot = found->second;
    }
    const auto *unit =
        snapshot.frontend
            ? snapshot.frontend->sourceGraph.findUnit(
                  snapshot.frontend->sourceGraph.sourceUnitForPath(
                      snapshot.rootPath))
            : nullptr;
    const lang::Formatter formatter(options);
    const std::string formatted =
        unit ? formatter.format(source, unit->proceduralText)
             : formatter.format(source);
    if (formatted == source) {
      sendJson(response(id, JsonValue(std::move(edits))));
      return;
    }

    edits.push_back(JsonObject{{"range", rangeJson(source, 0, source.size())},
                               {"newText", formatted}});
    sendJson(response(id, JsonValue(std::move(edits))));
  }

  static lang::FrontendOptions
  documentOptions(const AnalysisRequest &request,
                  const ProjectAnalysisInputs &project,
                  lang::FrontendWorkMetrics &metrics) {
    lang::FrontendOptions frontendOptions;
    frontendOptions.suggestEnumSwitchCases = !request.audit;
    // The raw-pointer audit multiplies analysis time by well over an order of
    // magnitude (41 s against 0.6 s for an eight-include file), so the
    // edit-path analysis never runs it. A separate background audit of the
    // published generation carries the profile's mode; see `runAuditWorker`.
    frontendOptions.rawPointerAudit = request.audit
                                          ? project.rawPointerAudit
                                          : lang::RawPointerAuditMode::Off;
    frontendOptions.reportLibraryAuditFindings =
        project.rawPointerAuditLibraryFindings;
    // Publish ordinary diagnostics/queries before speculative import trials.
    frontendOptions.suggestIncludes = false;
    frontendOptions.analyzeRecoveredProgram = true;
    frontendOptions.analyzeRecoveredSourceGraph = true;
    frontendOptions.requireEntryPoint = project.requireEntryPoint;
    frontendOptions.program = project.program;
    frontendOptions.generations = project.generations;
    frontendOptions.environment = project.program.environment;
    frontendOptions.synthesizeTestEntry = false;
    // Editor snapshots run the compiler through MIR, the single owner of
    // body-local borrow and lifetime checking, so the editor publishes the
    // same body diagnostics as `gti check` for the open file's code. HIR
    // performs concrete generic-instance discovery; lowering is scoped to the
    // program roots and the open file's declarations, and MIR lowers exactly
    // that HIR. Library instances nothing in the file reaches are the
    // library's own `gti check` concern. MIR's diagnostics arrive in
    // `FrontendResult::diagnostics` like every other phase's.
    frontendOptions.stopAfter = lang::FrontendPhase::Mir;
    frontendOptions.retainBodyQueryContext = !request.audit;
    if (!request.audit)
      frontendOptions.editedRange = request.editedRange;
    frontendOptions.cancellation = request.cancellation.get();
    frontendOptions.lowerEntryUnitOnly = true;
    // The editor does not need the bodies of library-only instances (trusted
    // declarations with only trusted arguments): their callers depend only
    // on signature contracts, and their own bodies are the library's
    // `gti check` concern. HIR omits those bodies and MIR lowers each such
    // instance as a signature-only declaration. See
    // FrontendOptions::lowerLibraryOnlyInstanceBodies and the MIR rejection
    // fallback below.
    frontendOptions.lowerLibraryOnlyInstanceBodies =
        !request.audit && request.remainingCompleteMirEdits != 0;
    // Likewise, standard-library bodies nothing in the open file reaches are
    // not analysed; their diagnostics are that library's `gti check` concern.
    frontendOptions.trustedBodies = lang::TrustedBodyAnalysis::Reachable;
    metrics.traceInstanceRequests = request.traceInstanceRequests;
    frontendOptions.workMetrics = &metrics;
    frontendOptions.cache = request.inputs->frontendSources.cache;
    // Library-only concrete instance analyses are reused across snapshots;
    // see InstanceAnalysisCache.
    frontendOptions.instanceCache =
        request.inputs->frontendSources.instanceCache;
    frontendOptions.mirVerificationCache =
        request.inputs->frontendSources.mirVerificationCache;
    // The standard-library prefix is analysed once per include graph and
    // adopted by every later snapshot; see SemanticPreambleCache.
    frontendOptions.preambleCache =
        request.inputs->frontendSources.preambleCache;
    // Normally defer missing preambles to runPreambleWorker. Large module
    // opens can opt into synchronous adoption after parsing.
    frontendOptions.deferPreambleBuild = true;
    frontendOptions.sourceGenerations =
        request.inputs->frontendSources.generations;
    frontendOptions.sourceDigests = request.inputs->frontendSources.digests;
    frontendOptions.target = project.configuration.target();
    frontendOptions.configurationFlags =
        project.configuration.configurationFlags();
    frontendOptions.declaredConfigurationFlags =
        project.configuration.declaredConfigurationFlags();
    frontendOptions.includeSearchRoots = project.includeSearchRoots;
    // Candidate scans are shared by every snapshot's import discovery.
    frontendOptions.includeDiscoveryCache =
        request.inputs->frontendSources.includeDiscoveryCache;
    frontendOptions.limits = project.compileLimits;
    return frontendOptions;
  }

  lang::FrontendResult
  analyzeSource(const std::filesystem::path &path,
                const AnalysisRequest &request,
                const ProjectAnalysisInputs &project,
                const lang::FrontendOptions &options) const {
    return lang::Frontend(options).analyze(
        path, request.source, {standardLibrary.prelude},
        request.inputs->sourceOverrides, {standardLibrary.root},
        project.packageSourceRoots);
  }

  DocumentAnalysis parseDocument(const std::filesystem::path &path,
                                 const AnalysisRequest &request,
                                 const ProjectAnalysisInputs &project,
                                 ParsedDocument &parsed) const {
    DocumentAnalysis syntax;
    syntax.rootPath = canonicalPath(path).string();
    auto options = documentOptions(request, project, parsed.metrics);
    options.stopAfter = lang::FrontendPhase::Parsing;
    auto start = SteadyClock::now();
    parsed.frontend = std::make_unique<lang::FrontendResult>(
        analyzeSource(path, request, project, options));
    parsed.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                         SteadyClock::now() - start)
                         .count();
    collectDocumentDiagnostics(syntax, *parsed.frontend, project, request,
                               parsed.frontend->diagnostics);
    return syntax;
  }

  void evaluateDocumentOutputs(lang::FrontendResult &frontend,
                               const AnalysisRequest &request,
                               const ProjectAnalysisInputs &project,
                               lang::FrontendOptions options,
                               const std::string &rootPath) const {
    if (request.audit || frontend.cancelled || !frontend.sourceValid ||
        !frontend.syntaxValid || !frontend.semanticValid ||
        lang::hasErrorDiagnostics(frontend.diagnostics))
      return;
    if (project.outputTargetRoot == rootPath) {
      (*project.outputEvaluator)(frontend, options);
    } else {
      // Resolve contracts in the target's import scope when editing a module.
      options.workMetrics = nullptr;
      options.retainBodyQueryContext = false;
      options.editedRange.reset();
      options.stopAfter = lang::FrontendPhase::Semantics;
      auto target = lang::Frontend(options).analyze(
          project.outputTargetRoot, std::nullopt, {standardLibrary.prelude},
          request.inputs->sourceOverrides, {standardLibrary.root},
          project.packageSourceRoots);
      frontend.cancelled |= target.cancelled;
      for (const auto &unit : target.sourceGraph.sourceUnits())
        if (!target.sourceGraph.isCompilerTrusted(unit.id))
          frontend.generationInputs.push_back(unit.path);
      if (!target.cancelled && target.sourceValid && target.syntaxValid &&
          target.semanticValid &&
          !lang::hasErrorDiagnostics(target.diagnostics)) {
        target.diagnostics.clear();
        (*project.outputEvaluator)(target, options);
        frontend.diagnostics.insert(
            frontend.diagnostics.end(),
            std::make_move_iterator(target.diagnostics.begin()),
            std::make_move_iterator(target.diagnostics.end()));
        frontend.generationMacroInputs.insert(
            frontend.generationMacroInputs.end(),
            target.generationMacroInputs.begin(),
            target.generationMacroInputs.end());
        frontend.generationInputs.insert(frontend.generationInputs.end(),
                                         target.generationInputs.begin(),
                                         target.generationInputs.end());
        for (const auto &name : target.sources.names())
          if (!frontend.sources.find(name))
            frontend.sources.set(name, *target.sources.find(name));
      }
    }
    for (const auto &name : project.sources.names())
      if (!frontend.sources.find(name))
        frontend.sources.set(name, *project.sources.find(name));
    frontend.trackedOutputs = {};
    lang::applyErrorLimit(frontend.diagnostics, options.limits.errorLimit);
  }

  DocumentAnalysis analyzeDocument(
      const AnalysisRequest &request, const ProjectAnalysisInputs &project,
      ParsedDocument *resume,
      const lang::Frontend::DiagnosticCheckpoint &observer = {}) const {
    const std::string &uri = request.uri;
    const std::string &source = request.source;
    DocumentAnalysis result;
    const std::optional<std::filesystem::path> filePath = filePathFromUri(uri);
    if (!filePath) {
      lang::SourceManager sources;
      sources.set("", source);
      const lang::Diagnostic diagnostic = lang::makeDiagnostic(
          "GTI-D0001", lang::DiagnosticPhase::Driver,
          lang::SourceSpan{"", 0, std::min<std::size_t>(source.size(), 1), 1},
          "GTI source dependencies require a file URI.");
      result.diagnostics.push_back(
          DiagnosticConverter(sources, "", uri, source).convert(diagnostic));
      return result;
    }

    const std::string rootPath = canonicalPath(*filePath).string();
    result.rootPath = rootPath;
    result.auditAvailable =
        project.rawPointerAudit != lang::RawPointerAuditMode::Off;
    auto frontendOptions =
        documentOptions(request, project, result.workMetrics);
    for (const auto &input : project.generationInputs)
      if (input.string() != rootPath)
        result.dependencies.try_emplace(fileUriFromPath(input), 0);
    DiagnosticConverter diagnostics(project.sources, rootPath, uri, source);
    for (const lang::Diagnostic &diagnostic : project.diagnostics) {
      result.diagnostics.push_back(diagnostics.convert(diagnostic));
    }
    if (!project.configurationValid) {
      // An invalid editor selection must not fabricate default-profile
      // semantics or inactive spans. Keep a current, empty semantic snapshot
      // so queries can return lexical/empty recovery instead of staying queued.
      result.frontend = std::make_shared<const lang::FrontendResult>();
      return result;
    }
    const SteadyClock::time_point frontendStart = SteadyClock::now();
    // A large module graph can occupy the whole scheduling budget on
    // its own. Build the prefix once on open, so the first edit can adopt
    // it instead of checking those imports alongside a preamble worker.
    constexpr unsigned completeMirWindow = 8;
    unsigned completeEdits = request.remainingCompleteMirEdits;
    if (resume && !request.audit &&
        request.trigger == AnalysisTrigger::Opened &&
        resume->metrics.sourceBytes > lang::lsp::AnalysisBudget::capacity) {
      const auto &graph = resume->frontend->sourceGraph;
      if (std::ranges::any_of(graph.sourceUnits(), [&](const auto &unit) {
            return !unit.entry && unit.moduleDeclaration &&
                   !graph.isCompilerTrusted(unit.id);
          })) {
        frontendOptions.deferPreambleBuild = false;
        // Start with the complete graph to avoid a second large lowering.
        // The usual scoped retry still controls diagnostic visibility.
        frontendOptions.lowerLibraryOnlyInstanceBodies = true;
        completeEdits = completeMirWindow;
      }
    }
    frontendOptions.confirmSignatureOnlyMir =
        !frontendOptions.lowerLibraryOnlyInstanceBodies;
    const auto analyze = [&] {
      ++result.frontendPasses;
      return analyzeSource(*filePath, request, project, frontendOptions);
    };
    if (resume) {
      result.workMetrics = std::move(resume->metrics);
      ++result.frontendPasses;
    }
    // On a bounded open the deferred preamble can use the time between
    // registration and publication. The worker owns its compilation state
    // and always looks up the exact prefix again before building.
    std::shared_ptr<lang::SemanticPreambleBuild> scheduled;
    auto observe = observer;
    if (resume && observer && request.trigger == AnalysisTrigger::Opened &&
        result.workMetrics.sourceBytes <= lang::lsp::AnalysisBudget::capacity) {
      observe = [&](auto stage, const auto &checked, const auto &model,
                    auto diagnostics) {
        observer(stage, checked, model, diagnostics);
        if (stage != lang::Frontend::DiagnosticStage::Registered ||
            !checked.deferredPreambleBuild || scheduled)
          return;
        // For a trusted-only prefix, keep the ordinary handoff. Switching
        // to a synthesized preamble on the first edit can displace the
        // library instances the opening analysis just cached.
        const auto &units = checked.deferredPreambleBuild->key().units;
        if (std::ranges::any_of(units, [&](const auto &unit) {
              return !checked.sourceGraph.isCompilerTrusted(unit.id);
            })) {
          scheduled = checked.deferredPreambleBuild;
          schedulePreambleBuild(scheduled, uri, request.generation);
          result.preambleAtRegistration = true;
        }
      };
    }
    lang::FrontendResult frontend =
        resume ? lang::Frontend(frontendOptions)
                     .analyzeParsed(*filePath, std::move(*resume->frontend),
                                    observe)
               : analyze();
    // Remember only a choice of lowering order. Always check the current
    // source. Periodically probe again so a changed program can recover the
    // cheaper path. An early semantic error does not use up a MIR attempt.
    // An editor hint for the entry unit cannot originate in an omitted library
    // body. It should neither trigger a repeat pass nor shorten the reuse
    // window.
    const bool hasNonHint =
        std::ranges::any_of(frontend.diagnostics, [](const auto &d) {
          return d.severity != lang::DiagnosticSeverity::Hint;
        });
    if (frontendOptions.lowerLibraryOnlyInstanceBodies) {
      result.remainingCompleteMirEdits = completeEdits;
      if (frontend.mirValid)
        --result.remainingCompleteMirEdits;
      // Omitted instances can have diagnostics of their own. If complete
      // lowering produced diagnostics after entering HIR, preserve the
      // ordinary editor's visibility rules by trying its scoped analysis.
      if (!frontend.cancelled && hasNonHint &&
          result.workMetrics.hirPasses != 0) {
        frontendOptions.lowerLibraryOnlyInstanceBodies = false;
        auto completeMetrics = std::move(result.workMetrics);
        auto scoped = analyze();
        if (scoped.needsLibraryBodyConfirmation(
                result.workMetrics.hirOmittedInstanceBodies) &&
            !(request.cancellation &&
              request.cancellation->load(std::memory_order_relaxed))) {
          frontendOptions.lowerLibraryOnlyInstanceBodies = true;
          result.workMetrics = std::move(completeMetrics);
          result.remainingCompleteMirEdits = 0;
        } else {
          result.remainingCompleteMirEdits = 0;
          frontend = std::move(scoped);
        }
      }
    } else if (frontend.confirmedWithLibraryBodies) {
      result.mirSignatureOnlyFallback = true;
      if (frontend.mirValid && !hasNonHint)
        result.remainingCompleteMirEdits = completeMirWindow;
    }
    lang::printRegionCheck(
        frontendOptions, [&](const lang::FrontendOptions &checked) {
          return analyzeSource(*filePath, request, project, checked);
        });
    if (project.outputEvaluator)
      evaluateDocumentOutputs(frontend, request, project, frontendOptions,
                              rootPath);
    result.frontendElapsedMicroseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            SteadyClock::now() - frontendStart)
            .count());
    if (resume)
      result.frontendElapsedMicroseconds += resume->elapsed;
    if (frontend.deferredPreambleBuild &&
        frontend.deferredPreambleBuild != scheduled)
      schedulePreambleBuild(std::move(frontend.deferredPreambleBuild), uri,
                            request.generation);
    // HIR and MIR run so that instantiated generic bodies and body-local
    // borrow checking report the same diagnostics as `gti check`; those
    // diagnostics are already in `frontend.diagnostics`. No editor query
    // reads HIR, failure metadata or MIR, so they are released here instead
    // of being retained with every open document's snapshot.
    frontend.hir = lang::HirProgram{};
    frontend.failureMetadata = lang::FailureMetadata{};
    frontend.mir = lang::MirProgram{};
    frontend.includeSuggestionsRequested =
        !request.audit && lang::canSuggestIncludes(frontend);
    if (frontend.includeSuggestionsRequested) {
      result.includeSuggestionOptions = frontendOptions;
      result.includeSuggestionOptions->workMetrics = nullptr;
    }
    auto snapshot = std::make_shared<lang::FrontendResult>(std::move(frontend));
    if (!project.outputEvaluator)
      result.bodyContext = lang::EditorBodyDiagnostics::takeFrom(snapshot);
    result.frontend = std::move(snapshot);
    if (result.frontend->cancelled)
      return result;
    collectDocumentDiagnostics(result, *result.frontend, project, request,
                               result.frontend->diagnostics);
    return result;
  }

  static void collectDocumentDiagnostics(
      DocumentAnalysis &result, const lang::FrontendResult &analysis,
      const ProjectAnalysisInputs &project, const AnalysisRequest &request,
      std::span<const lang::Diagnostic> diagnostics) {
    const auto &rootPath = result.rootPath;
    for (const lang::SourceUnit &unit : analysis.sourceGraph.sourceUnits()) {
      const std::string loadedSource = unit.path.string();
      const auto generation =
          request.inputs->frontendSources.generations.find(loadedSource);
      result.sourceIdentities.emplace(
          loadedSource,
          lang::lsp::FrontendSourceIdentity{
              .generation =
                  generation ==
                          request.inputs->frontendSources.generations.end()
                      ? 0
                      : generation->second,
              .digest = unit.sourceDigest});
      if (unit.id != analysis.sourceGraph.entryUnit() &&
          loadedSource != rootPath) {
        result.dependencies.emplace(
            fileUriFromPath(std::filesystem::path(loadedSource)),
            unit.sourceDigest);
      }
      for (const auto &file : unit.embeddedFiles) {
        if (!file.path.empty())
          result.dependencies.try_emplace(fileUriFromPath(file.path),
                                          file.digest);
        if (!file.lookupPath.empty())
          result.dependencies.try_emplace(
              authoredFileUriFromPath(file.lookupPath), 0);
      }
    }
    for (const auto &import : analysis.sourceGraph.imports()) {
      if (import.lookupPath && import.lookupPath->string() != rootPath)
        result.dependencies.try_emplace(fileUriFromPath(*import.lookupPath), 0);
      if (import.authoredLookupPath &&
          import.authoredLookupPath->string() != rootPath)
        result.dependencies.try_emplace(
            authoredFileUriFromPath(*import.authoredLookupPath), 0);
    }
    for (const auto &input : analysis.generationInputs)
      if (input.string() != rootPath)
        result.dependencies.try_emplace(fileUriFromPath(input), 0);
    for (const auto &input : analysis.generationMacroInputs)
      result.dependencies.try_emplace(fileUriFromPath(input.root / input.path),
                                      0);
    DiagnosticConverter converter(analysis.sources, rootPath, request.uri,
                                  request.source);
    for (const lang::Diagnostic &diagnostic : diagnostics) {
      if (project.warnings.suppresses(diagnostic) ||
          project.packageWarnings.suppresses(diagnostic,
                                             analysis.sourceGraph)) {
        continue;
      }
      result.diagnostics.push_back(converter.convert(diagnostic));
    }
  }

  std::shared_ptr<const AnalysisInputs> captureAnalysisInputsLocked() {
    auto inputs = std::make_shared<AnalysisInputs>();
    if (frontendTracePath)
      inputs->traceId = ++analysisInputTraceId;
    for (const auto &[documentUri, documentSource] : documents) {
      const std::optional<std::filesystem::path> path =
          filePathFromUri(documentUri);
      if (!path) {
        continue;
      }
      inputs->sourceOverrides[canonicalPath(*path).string()] = documentSource;
      if (const auto current = contentGenerations.find(documentUri);
          current != contentGenerations.end()) {
        inputs->documentGenerations[documentUri] = current->second;
      }
    }
    inputs->frontendSources = frontendSnapshots.capture();
    return inputs;
  }

  AnalysisRequest
  makeAnalysisRequestLocked(const std::string &uri,
                            std::optional<std::int64_t> version,
                            std::uint64_t generation, AnalysisTrigger trigger,
                            std::shared_ptr<const AnalysisInputs> inputs = {}) {
    AnalysisRequest request{.uri = uri,
                            .source = documents.at(uri),
                            .version = version,
                            .generation = generation,
                            .trigger = trigger,
                            .inputs = inputs ? std::move(inputs)
                                             : captureAnalysisInputsLocked()};
    if (trigger == AnalysisTrigger::DocumentChanged) {
      const auto previous = analysisSnapshots.find(uri);
      if (previous != analysisSnapshots.end())
        request.remainingCompleteMirEdits =
            previous->second.remainingCompleteMirEdits;
    }
    if (progressiveOpenDiagnostics &&
        trigger == AnalysisTrigger::DependencyChanged) {
      const auto prior = diagnosticsByRoot.find(uri);
      if (prior != diagnosticsByRoot.end()) {
        for (const auto &d : prior->second) {
          if (d.uri != uri || *d.source != request.source ||
              !d.diagnostic.constructorOverloadFailure)
            continue;
          const auto &span = d.diagnostic.primary;
          request.editedRange.emplace(span.start, span.end, true, true);
          request.priorLookup = d.diagnostic;
          break;
        }
      }
    }
    request.includeDiscoveryGeneration = includeDiscoveryGeneration;
    request.projectProfile = projectProfile;
    request.projectEnvironment = projectEnvironment;
    return request;
  }

  bool sourceInputsCurrentLocked(
      const std::unordered_map<std::string, std::uint64_t> &dependencies,
      const std::unordered_map<std::string, std::uint64_t> &documentGenerations,
      const lang::lsp::FrontendSourceSnapshot &sources) const {
    for (const auto &[dependency, digest] : dependencies) {
      const auto overlay = documents.find(dependency);
      const auto capturedDocument = documentGenerations.find(dependency);
      // Opening exactly the bytes read from disk preserves this result.
      if (overlay != documents.end() &&
          capturedDocument == documentGenerations.end() && digest != 0 &&
          digest == lang::sourceTextDigest(overlay->second))
        continue;
      if (const auto path = filePathFromUri(dependency)) {
        const std::string canonical = canonicalPath(*path).string();
        const auto captured = sources.generations.find(canonical);
        const auto expected =
            captured == sources.generations.end() ? 0 : captured->second;
        if (frontendSnapshots.generation(canonical) != expected)
          return false;
      }
      if (overlay == documents.end())
        continue;
      const auto current = contentGenerations.find(dependency);
      if (capturedDocument == documentGenerations.end() ||
          current == contentGenerations.end() ||
          capturedDocument->second != current->second)
        return false;
    }
    return true;
  }

  // `openedDigest` is the digest of a newly opened overlay. A root whose
  // published analysis read exactly that text sees no change and keeps its
  // result; opening a file the editor merely navigated to is then free.
  //
  // A dependant keeps its published diagnostics until its own re-analysis
  // replaces them. `publicationsForLocked` still drops any diagnostic whose
  // file text is no longer the one it was computed for, so the editor never
  // sees a range from a superseded version of an open file.
  void invalidateDependentsLocked(
      const std::string &changedUri, std::vector<AnalysisRequest> &requests,
      std::optional<std::uint64_t> openedDigest = std::nullopt,
      const std::string &authoredUri = {}) {
    forEachDependentLocked(changedUri, openedDigest, authoredUri,
                           [&](const auto &root) {
                             invalidateDependencyRootLocked(root, requests);
                           });
  }

  template <typename Visit>
  void forEachDependentLocked(const std::string &changedUri,
                              std::optional<std::uint64_t> openedDigest,
                              const std::string &authoredUri, Visit visit) {
    const auto authoredPath = filePathFromUri(authoredUri);
    for (const auto &[rootUri, dependencies] : dependenciesByRoot) {
      const auto snapshot = analysisSnapshots.find(rootUri);
      const bool discovering = snapshot != analysisSnapshots.end() &&
                               snapshot->second.includeSuggestionsRequested;
      const auto dependency = dependencies.find(changedUri);
      const bool authoredDependency =
          !authoredUri.empty() &&
          (dependencies.contains(authoredUri) ||
           (dependency == dependencies.end() && authoredPath &&
            std::any_of(dependencies.begin(), dependencies.end(),
                        [&](const auto &entry) {
                          const auto path = filePathFromUri(entry.first);
                          return path &&
                                 sameNotificationEntry(*path, *authoredPath);
                        })));
      if (rootUri == changedUri || (dependency == dependencies.end() &&
                                    !authoredDependency && !discovering)) {
        continue;
      }
      if (openedDigest && dependency != dependencies.end() &&
          dependency->second != 0 && dependency->second == *openedDigest) {
        continue;
      }
      visit(rootUri);
    }
  }

  void invalidateDependencyRootLocked(const std::string &rootUri,
                                      std::vector<AnalysisRequest> &requests) {
    pendingAnalyses.erase(rootUri);
    const auto generation = advanceAnalysisGenerationLocked(rootUri);
    if (documents.contains(rootUri)) {
      const auto version = documentVersions.find(rootUri);
      requests.push_back(makeAnalysisRequestLocked(
          rootUri,
          version == documentVersions.end()
              ? std::nullopt
              : std::optional<std::int64_t>(version->second),
          generation, AnalysisTrigger::DependencyChanged));
    }
  }

  void scheduleAnalyses(std::vector<AnalysisRequest> requests) {
    for (AnalysisRequest &request : requests) {
      scheduleAnalysis(std::move(request));
    }
  }

  void rejectPendingSemanticRequests(const std::string &uri, int code,
                                     std::string_view message) {
    std::deque<PendingSemanticRequest> rejected;
    {
      const std::lock_guard lock(stateMutex);
      for (auto request = pendingSemanticRequests.begin();
           request != pendingSemanticRequests.end();) {
        if (request->uri != uri) {
          ++request;
          continue;
        }
        rejected.push_back(std::move(*request));
        request = pendingSemanticRequests.erase(request);
      }
    }
    for (PendingSemanticRequest &request : rejected) {
      sendJson(errorResponse(request.id, code, message));
    }
  }

  void rejectPendingSemanticGeneration(const std::string &uri,
                                       std::uint64_t generation, int code,
                                       std::string_view message) {
    std::deque<PendingSemanticRequest> rejected;
    {
      const std::lock_guard lock(stateMutex);
      for (auto request = pendingSemanticRequests.begin();
           request != pendingSemanticRequests.end();) {
        if (request->uri != uri || request->generation != generation) {
          ++request;
          continue;
        }
        rejected.push_back(std::move(*request));
        request = pendingSemanticRequests.erase(request);
      }
    }
    for (PendingSemanticRequest &request : rejected) {
      sendJson(errorResponse(request.id, code, message));
    }
  }

  void
  rejectPendingSemanticRequests(const std::vector<AnalysisRequest> &requests,
                                int code, std::string_view message) {
    std::unordered_set<std::string> rejected;
    for (const AnalysisRequest &request : requests) {
      if (rejected.insert(request.uri).second) {
        rejectPendingSemanticRequests(request.uri, code, message);
      }
    }
  }

  void dispatchSemanticRequests(std::deque<PendingSemanticRequest> requests) {
    for (PendingSemanticRequest &request : requests) {
      std::string source;
      AnalysisSnapshot snapshot;
      bool current = false;
      {
        const std::lock_guard lock(stateMutex);
        const auto document = documents.find(request.uri);
        const auto generation = analysisGenerations.find(request.uri);
        const auto found = analysisSnapshots.find(request.uri);
        if (document != documents.end() &&
            generation != analysisGenerations.end() &&
            generation->second == request.generation &&
            found != analysisSnapshots.end() &&
            found->second.generation == request.generation &&
            found->second.frontend != nullptr) {
          if (request.kind == SemanticRequestKind::Hover)
            found->second.indexHoverSource(document->second);
          else
            source = document->second;
          snapshot = found->second;
          current = true;
        }
      }
      const std::optional<Position> position =
          positionMember(member(&request.params, "position"));
      if (!current) {
        sendJson(errorResponse(request.id, -32801, "Content modified"));
      } else if (request.kind == SemanticRequestKind::Tokens) {
        semanticTokens(&request.id, &request.params);
      } else if (request.kind == SemanticRequestKind::Hover) {
        if (!position) {
          sendJson(response(request.id, nullptr));
        } else {
          respondHover(&request.id, *position, snapshot);
        }
      } else if (request.kind == SemanticRequestKind::Definition) {
        if (!position) {
          sendJson(response(request.id, nullptr));
        } else {
          respondDefinition(&request.id, request.uri, *position, source,
                            snapshot);
        }
      } else {
        respondSemanticFeature(request.kind, &request.id, &request.params,
                               request.uri, source, snapshot);
      }
    }
  }

  void cancelRequest(const JsonValue *params) {
    const std::string idKey = requestIdKey(member(params, "id"));
    if (idKey.empty()) {
      return;
    }

    std::deque<CompletionRequest> canceled;
    std::deque<PendingSemanticRequest> canceledSemantic;
    {
      const std::lock_guard lock(stateMutex);
      for (auto request = completionRequests.begin();
           request != completionRequests.end();) {
        if (request->idKey != idKey) {
          ++request;
          continue;
        }
        canceled.push_back(std::move(*request));
        request = completionRequests.erase(request);
      }
      if (const auto active = activeCompletionRequests.find(idKey);
          active != activeCompletionRequests.end()) {
        active->second.request.cancellation->store(true,
                                                   std::memory_order_relaxed);
        canceledRequests.insert(idKey);
      }
      for (auto request = pendingSemanticRequests.begin();
           request != pendingSemanticRequests.end();) {
        if (request->idKey != idKey) {
          ++request;
          continue;
        }
        canceledSemantic.push_back(std::move(*request));
        request = pendingSemanticRequests.erase(request);
      }
    }
    for (CompletionRequest &request : canceled) {
      sendJson(errorResponse(request.id, -32800, "Request cancelled"));
    }
    for (PendingSemanticRequest &request : canceledSemantic) {
      sendJson(errorResponse(request.id, -32800, "Request cancelled"));
    }
    completionCondition.notify_all();
  }

  void scheduleCompletion(CompletionRequest request) {
    std::deque<CompletionRequest> dropped;
    {
      const std::lock_guard lock(stateMutex);
      if (stoppingCompletion) {
        return;
      }
      for (const auto &[id, active] : activeCompletionRequests) {
        if (active.request.uri != request.uri)
          continue;
        if (lang::LanguageQueries::extendedQualifiedCompletionOffset(
                active.request.source, active.request.byteOffset,
                request.source) == request.byteOffset) {
          if (active.request.generation == request.generation)
            active.superseded.store(true, std::memory_order_relaxed);
        } else {
          active.request.cancellation->store(true, std::memory_order_relaxed);
        }
      }
      for (auto queued = completionRequests.begin();
           queued != completionRequests.end();) {
        if (queued->uri != request.uri) {
          ++queued;
          continue;
        }
        dropped.push_back(std::move(*queued));
        queued = completionRequests.erase(queued);
      }
      constexpr std::size_t queueLimit = 32;
      if (completionRequests.size() >= queueLimit) {
        dropped.push_back(std::move(completionRequests.front()));
        completionRequests.pop_front();
      }
      completionRequests.push_back(std::move(request));
    }
    for (CompletionRequest &obsolete : dropped) {
      sendJson(errorResponse(obsolete.id, -32802,
                             "Superseded by a newer completion request"));
    }
    completionCondition.notify_one();
  }

  void runCompletionWorker() {
    struct PreviousCompletion {
      std::string uri;
      std::uint64_t surroundingInputsGeneration;
      std::string source;
      lang::CompletionResult result;
    };
    std::optional<PreviousCompletion> previous;
    while (true) {
      CompletionRequest request;
      std::atomic<bool> superseded{false};
      {
        std::unique_lock lock(stateMutex);
        completionCondition.wait(lock, [this] {
          return stoppingCompletion || !completionRequests.empty();
        });
        if (stoppingCompletion && completionRequests.empty()) {
          return;
        }
        request = std::move(completionRequests.front());
        completionRequests.pop_front();
        ++activeCompletions;
        activeCompletionRequests.emplace(
            request.idKey, ActiveCompletionRequest{request, superseded});
      }

      lang::CompletionResult completion;
      bool current = false;
      bool canceled = false;
      {
        const std::lock_guard lock(stateMutex);
        const auto generation = analysisGenerations.find(request.uri);
        current = documents.contains(request.uri) &&
                  generation != analysisGenerations.end() &&
                  generation->second == request.generation;
        canceled = canceledRequests.contains(request.idKey);
      }
      if (current && !canceled &&
          !request.cancellation->load(std::memory_order_relaxed)) {
        lang::FrontendWorkMetrics workMetrics;
        recordFrontendWork("completion-started", request.uri,
                           request.generation, 0, workMetrics, std::nullopt,
                           false, request.idKey);
        const SteadyClock::time_point frontendStart = SteadyClock::now();
        try {
          std::optional<lang::CompletionResult> narrowed;
          if (previous && previous->uri == request.uri &&
              previous->surroundingInputsGeneration ==
                  request.surroundingInputsGeneration)
            narrowed = lang::LanguageQueries::narrowCompletion(
                previous->result, previous->source, request.source,
                request.byteOffset);
          if (narrowed) {
            completion = std::move(*narrowed);
          } else {
            ProjectAnalysisInputs project = resolveProjectAnalysisInputs(
                request.entryPath, request.projectProfile,
                request.projectEnvironment, executionProfileOverride,
                rawPointerAuditOverride, errorLimitOverride, standardLibrary,
                request.sourceOverrides, request.cancellation.get());
            if (project.configurationValid) {
              completion = lang::LanguageQueries().complete(
                  {.entryPath = request.entryPath,
                   .source = request.source,
                   .byteOffset = request.byteOffset,
                   .includeSnippets = request.snippetSupport,
                   .retainQualifiedCandidates = true,
                   .target = project.configuration.target(),
                   .configurationFlags =
                       project.configuration.configurationFlags(),
                   .declaredConfigurationFlags =
                       project.configuration.declaredConfigurationFlags(),
                   .environment = project.program.environment,
                   // Completion is latency-critical and offers no diagnostics;
                   // the audit is background work (see `runAuditWorker`).
                   .rawPointerAudit = lang::RawPointerAuditMode::Off,
                   .trustedBodies = lang::TrustedBodyAnalysis::Reachable,
                   .limits = project.compileLimits,
                   .preludePaths = {standardLibrary.prelude},
                   .sourceOverrides = request.sourceOverrides,
                   .standardLibraryRoots = {standardLibrary.root},
                   .packageSourceRoots = project.packageSourceRoots,
                   .workMetrics = &workMetrics,
                   .cache = request.frontendSources.cache,
                   .instanceCache = request.frontendSources.instanceCache,
                   .preambleCache = request.frontendSources.preambleCache,
                   .cancellation = request.cancellation.get(),
                   .sourceGenerations = request.frontendSources.generations,
                   .sourceDigests = request.frontendSources.digests,
                   .deferPreambleBuild = true,
                   .program = project.program,
                   .generations = project.generations,
                   .requireEntryPoint = project.requireEntryPoint});
            }
          }
        } catch (const std::exception &) {
          completion = {};
        }
        const std::uint64_t elapsedMicroseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                SteadyClock::now() - frontendStart)
                .count());
        recordFrontendWork(
            (request.cancellation->load(std::memory_order_relaxed) ||
             superseded.load(std::memory_order_relaxed))
                ? "completion-cancelled"
                : "completion",
            request.uri, request.generation, elapsedMicroseconds, workMetrics,
            std::nullopt, false, request.idKey);
      }
      std::unordered_map<std::string, std::uint64_t> completionDependencies;
      for (const auto &[path, digest] : completion.sourceDigests)
        completionDependencies.emplace(fileUriFromPath(path), digest);
      for (const auto &path : completion.sourceLookupPaths)
        completionDependencies.try_emplace(authoredFileUriFromPath(path), 0);
      {
        const std::lock_guard lock(stateMutex);
        const auto generation = analysisGenerations.find(request.uri);
        current = current && documents.contains(request.uri) &&
                  generation != analysisGenerations.end() &&
                  generation->second == request.generation &&
                  sourceInputsCurrentLocked(completionDependencies,
                                            request.documentGenerations,
                                            request.frontendSources);
        canceled = canceled || canceledRequests.erase(request.idKey) > 0;
        activeCompletionRequests.erase(request.idKey);
      }
      if (canceled) {
        sendJson(errorResponse(request.id, -32800, "Request cancelled"));
      } else if (!current) {
        sendJson(errorResponse(request.id, -32801, "Content modified"));
      } else if (request.cancellation->load(std::memory_order_relaxed) ||
                 superseded.load(std::memory_order_relaxed)) {
        sendJson(errorResponse(request.id, -32802,
                               "Superseded by a newer completion request"));
      } else {
        sendJson(response(request.id,
                          completionListJson(completion, request.source,
                                             request.snippetSupport,
                                             request.markdownDocumentation)));
      }
      // A prefix-only edit may finish the original marker after its document
      // version expired. Its response above remains ContentModified. Only
      // the next verified extension of that same input may use its names.
      if (!canceled && !request.cancellation->load(std::memory_order_relaxed)) {
        if (completion.qualifiedPrefix)
          previous.emplace(PreviousCompletion{
              request.uri, request.surroundingInputsGeneration,
              std::move(request.source), std::move(completion)});
        else
          previous.reset();
      }
      {
        const std::lock_guard lock(stateMutex);
        --activeCompletions;
      }
      completionCondition.notify_all();
      // A waiting audit may start once nothing interactive is pending.
      auditCondition.notify_all();
    }
  }

  // The wait before an edit-triggered analysis may start: the document's
  // median recent analysis time within the fixed bounds, or the pinned value.
  [[nodiscard]] std::chrono::microseconds
  updateDebounceLocked(const std::string &uri) const {
    if (fixedUpdateDebounce) {
      return *fixedUpdateDebounce;
    }
    const auto history = analysisDurations.find(uri);
    if (history == analysisDurations.end() || history->second.empty()) {
      return minimumUpdateDebounce;
    }
    std::vector<std::chrono::microseconds> sorted(history->second.begin(),
                                                  history->second.end());
    std::sort(sorted.begin(), sorted.end());
    return std::clamp<std::chrono::microseconds>(sorted[sorted.size() / 2],
                                                 minimumUpdateDebounce,
                                                 maximumUpdateDebounce);
  }

  void cancelBodyQueryLocked() {
    if (bodyCancellation)
      bodyCancellation->store(true, std::memory_order_relaxed);
    bodyCancellation.reset();
    pendingBodyQuery.reset();
  }

  void forgetBodyBaselineLocked() {
    if (bodyBaseline)
      retireSnapshotLocked(std::move(bodyBaseline));
    cancelBodyQueryLocked();
    bodyRecovery.reset();
    lastBodyDiagnostics.clear();
    lastBodyBorrowProof = false;
  }

  // Only the first small edit after a completed analysis can start early.
  // A second keystroke before completion still coalesces with the burst.
  bool settledEditLocked(const AnalysisRequest &request) const {
    if (fixedUpdateDebounce || !request.singleLineProgressiveEdit ||
        request.trigger != AnalysisTrigger::DocumentChanged)
      return false;
    const auto prior = analysisSnapshots.find(request.uri);
    return prior != analysisSnapshots.end() &&
           prior->second.generation + 1 == request.generation;
  }

  void runBodyWorker() {
    while (true) {
      BodyEdit request;
      std::shared_ptr<const BodyBaseline> baseline;
      std::shared_ptr<const BodyRecovery> recovery;
      bool checkBorrows = false;
      {
        std::unique_lock lock(stateMutex);
        bodyCondition.wait(
            lock, [this] { return stoppingAnalysis || pendingBodyQuery; });
        if (stoppingAnalysis)
          return;
        request = std::move(*pendingBodyQuery);
        pendingBodyQuery.reset();
        baseline = bodyBaseline;
        recovery = bodyRecovery;
        checkBorrows =
            !recovery && (!lang::hasErrorDiagnostics(lastBodyDiagnostics) ||
                          lastBodyBorrowProof);
        if (!baseline || !sourceInputsCurrentLocked(
                             baseline->dependencies,
                             baseline->documentGenerations, baseline->inputs))
          continue;
      }
      // The full frontend is scheduled independently, even if the foreground
      // query cannot answer, is superseded, or reaches a compiler limit.
      std::optional<std::vector<lang::Diagnostic>> answer;
      const bool restored =
          baseline->rejectedSource
              ? *baseline->rejectedSource == request.source
              : baseline->context->matchesSource(request.source);
      bool reproduced = false;
      bool borrowProof = false;
      try {
        if (restored)
          answer.emplace();
        else if (baseline->context)
          answer = baseline->context->check(
              request.source, request.cancellation.get(),
              checkBorrows ? &borrowProof : nullptr);
        // A recovery pass may diagnose both a missing expression and the
        // resulting incomplete function. Only retire its published set if
        // the same isolated checker can account for every diagnostic.
        if (answer && recovery && !restored)
          reproduced = baseline->context->reproducesRecovery(
              recovery->source, recovery->diagnostics,
              request.cancellation.get());
      } catch (const std::exception &error) {
        std::cerr << "Body diagnostic query failed: " << error.what() << '\n';
      } catch (...) {
        std::cerr << "Body diagnostic query failed with an unknown exception\n";
      }
      if (!answer) {
        // The foreground checker declined. The full frontend is the only
        // source of diagnostics for this edit, so release its first slot.
        std::lock_guard lock(stateMutex);
        if (bodyCancellation == request.cancellation)
          bodyCancellation.reset();
        const auto pending = pendingAnalyses.find(request.uri);
        if (pending != pendingAnalyses.end() &&
            pending->second.generation == request.generation &&
            settledEditLocked(pending->second)) {
          pending->second.readyAt = SteadyClock::now();
          analysisCondition.notify_one();
        }
        continue;
      }
      const std::lock_guard publicationLock(analysisPublicationMutex);
      std::vector<DiagnosticPublication> publications;
      {
        std::lock_guard lock(stateMutex);
        if (bodyCancellation == request.cancellation)
          bodyCancellation.reset();
        const auto latest = analysisSnapshots.find(request.uri);
        if (stoppingAnalysis || baseline != bodyBaseline ||
            !documents.contains(request.uri) ||
            analysisGenerations.at(request.uri) != request.generation ||
            (latest != analysisSnapshots.end() &&
             latest->second.generation == request.generation) ||
            !sourceInputsCurrentLocked(baseline->dependencies,
                                       baseline->documentGenerations,
                                       baseline->inputs))
          continue;
        // Include advice or a full pass may have supplied other diagnostics in
        // the meantime. Never replace another provider's result.
        const auto previous = diagnosticsByRoot.find(request.uri);
        if (previous == diagnosticsByRoot.end())
          continue;
        const bool ownsRecovery =
            reproduced && recovery == bodyRecovery &&
            std::ranges::all_of(previous->second,
                                [&](const LspDiagnostic &d) {
                                  return *d.source == recovery->source;
                                }) &&
            std::ranges::equal(previous->second, recovery->diagnostics, {},
                               &LspDiagnostic::diagnostic);
        if (!restored && !ownsRecovery &&
            !std::ranges::equal(previous->second, lastBodyDiagnostics, {},
                                &LspDiagnostic::diagnostic))
          continue;
        // An empty partial result can retract only this provider's own error.
        if (answer->empty() && previous->second.empty() &&
            baseline->diagnostics.empty())
          continue;
        std::vector<LspDiagnostic> current;
        for (const auto &d : baseline->diagnostics) {
          // Only the exact undo reuses locations in the edited document.
          const auto inRoot = [&](const auto &location) {
            return location.uri == request.uri;
          };
          // A completed type error can have stopped the full pass before
          // MIR. Do not bring back imported errors for different root text.
          if (!restored && baseline->importedRejection &&
              d.diagnostic.severity == lang::DiagnosticSeverity::Error &&
              std::ranges::find(previous->second, d.diagnostic,
                                &LspDiagnostic::diagnostic) ==
                  previous->second.end())
            continue;
          if (restored ||
              (!inRoot(d) && !std::ranges::any_of(d.related, inRoot) &&
               !std::ranges::any_of(d.fixes, inRoot)))
            current.push_back(d);
        }
        if (!answer->empty()) {
          DiagnosticConverter converter(baseline->context->baselineSources(),
                                        baseline->path, request.uri,
                                        request.source);
          for (const auto &d : *answer)
            current.push_back(converter.convert(d));
        }
        std::unordered_set<std::string> affected{request.uri};
        for (const auto &d : previous->second)
          affected.insert(d.uri);
        bodyRecovery.reset();
        lastBodyBorrowProof = borrowProof;
        lastBodyDiagnostics.clear();
        for (const auto &d : current) {
          affected.insert(d.uri);
          lastBodyDiagnostics.push_back(d.diagnostic);
        }
        bindEarlyRepairs(current, request.uri, request.generation,
                         baseline->dependencies, baseline->documentGenerations,
                         baseline->inputs);
        diagnosticsByRoot[request.uri] = std::move(current);
        publications = publicationsForLocked(affected);
      }
      std::string_view stage;
      if (progressiveOpenDiagnostics)
        stage = restored && baseline->rejectedSource ? "diagnosticRestoration"
                : restored && !baseline->importedRejection
                    ? "verifiedRestoration"
                : borrowProof ? "borrowChecking"
                              : "bodyChecking";
      publish(std::move(publications), stage);
    }
  }

  void scheduleAnalysis(AnalysisRequest request) {
    request.traceInstanceRequests = frontendTracePath.has_value();
    {
      const std::lock_guard lock(stateMutex);
      if (stoppingAnalysis) {
        return;
      }
      const SteadyClock::time_point now = SteadyClock::now();
      if (bodyBaseline && bodyBaseline->uri == request.uri) {
        if (request.trigger == AnalysisTrigger::DocumentChanged) {
          cancelBodyQueryLocked();
          bodyCancellation = std::make_shared<std::atomic<bool>>(false);
          pendingBodyQuery.emplace(BodyEdit{request.uri, request.source,
                                            request.generation,
                                            bodyCancellation});
          bodyCondition.notify_one();
        } else {
          forgetBodyBaselineLocked();
        }
      }
      switch (request.trigger) {
      case AnalysisTrigger::DocumentChanged:
      case AnalysisTrigger::DependencyChanged: {
        // A progressive single-line edit can inherit the queued open's
        // immediate slot. Further edits coalesce normally.
        const auto queued = pendingAnalyses.find(request.uri);
        const bool replacesOpen =
            request.trigger == AnalysisTrigger::DocumentChanged &&
            request.singleLineProgressiveEdit &&
            queued != pendingAnalyses.end() &&
            queued->second.trigger == AnalysisTrigger::Opened;
        // Each further edit restarts the wait, so a typing burst is analysed
        // once, from its final text, and stops a running analysis of the
        // document, whose result would only be discarded.
        // Rechecking an applied compiler fix is interactive: the client
        // needs the updated diagnostics as soon as the compiler proves them.
        const bool noBodyQuery =
            !pendingBodyQuery || pendingBodyQuery->uri != request.uri;
        const bool immediate = ((replacesOpen || request.appliedPublishedFix) &&
                                !fixedUpdateDebounce) ||
                               (noBodyQuery && settledEditLocked(request));
        request.readyAt =
            immediate ? now : now + updateDebounceLocked(request.uri);
        break;
      }
      case AnalysisTrigger::Opened:
      case AnalysisTrigger::ProjectChanged:
        request.readyAt = now;
        break;
      }
      if (!pendingAnalyses.contains(request.uri)) {
        analysisOrder.push_back(request.uri);
      }
      pendingAnalyses[request.uri] = std::move(request);
    }
    analysisCondition.notify_one();
  }

  // Takes the next runnable analysis, or nothing. A document already being
  // analysed is not started again on another worker: its newer request stays
  // pending until the running analysis finishes, so rapid edits to one file
  // cannot occupy the whole pool with results that will be discarded. A
  // debounced request is not runnable before `readyAt` unless a semantic
  // request is waiting on its document or the server is draining; `wake`
  // receives the earliest deferred start so the caller can sleep until it.
  [[nodiscard]] std::optional<AnalysisRequest>
  takeNextAnalysisLocked(SteadyClock::time_point now,
                         std::optional<SteadyClock::time_point> &wake) {
    // One Glazier root loads about 1 MiB of source and expands to several
    // GiB during verification. Use the last measured transitive source size
    // (including imports), so small independent refreshes can still overlap.
    const auto charge = [&](const AnalysisRequest &request) {
      const auto snapshot = analysisSnapshots.find(request.uri);
      const auto bytes = snapshot == analysisSnapshots.end()
                             ? 0
                             : snapshot->second.loadedSourceBytes;
      return lang::lsp::AnalysisBudget::charge(request.source.size(), bytes);
    };
    const auto foregroundFits = [&](const AnalysisRequest &request) {
      if (analysisBudget.fits(charge(request)))
        return true;
      for (const auto &uri : backgroundAnalyses) {
        if (!activeIncludeSuggestionUris.contains(uri) &&
            std::ranges::none_of(
                pendingSemanticRequests,
                [&](const auto &waiting) { return waiting.uri == uri; }))
          activeAnalysisCancellations.at(uri)->store(true,
                                                     std::memory_order_relaxed);
      }
      return false;
    };
    const auto take =
        [this, &charge](std::unordered_map<std::string,
                                           AnalysisRequest>::iterator pending) {
          AnalysisRequest request = std::move(pending->second);
          request.admittedSourceBytes = charge(request);
          analysisBudget.admit(request.admittedSourceBytes);
          pendingAnalyses.erase(pending);
          activeAnalysisUris.insert(request.uri);
          activeAnalysisCancellations[request.uri] = request.cancellation;
          return request;
        };
    // A queued hover, definition, or similar request waits for its
    // document's analysis. Run that analysis before dependants queued
    // ahead of it; the order entry it leaves behind is skipped later.
    for (const PendingSemanticRequest &waiting : pendingSemanticRequests) {
      const auto pending = pendingAnalyses.find(waiting.uri);
      if (pending != pendingAnalyses.end() &&
          !activeAnalysisUris.contains(waiting.uri)) {
        return foregroundFits(pending->second) ? std::optional(take(pending))
                                               : std::nullopt;
      }
    }
    auto background = pendingAnalyses.end();
    for (auto entry = analysisOrder.begin(); entry != analysisOrder.end();) {
      const auto pending = pendingAnalyses.find(*entry);
      if (pending == pendingAnalyses.end()) {
        entry = analysisOrder.erase(entry);
        continue;
      }
      if (activeAnalysisUris.contains(*entry)) {
        ++entry;
        continue;
      }
      if (pending->second.readyAt > now) {
        if (!wake || pending->second.readyAt < *wake) {
          wake = pending->second.readyAt;
        }
        ++entry;
        continue;
      }
      const auto trigger = pending->second.trigger;
      if (trigger == AnalysisTrigger::Opened ||
          trigger == AnalysisTrigger::DocumentChanged) {
        if (!foregroundFits(pending->second))
          return std::nullopt;
        analysisOrder.erase(entry);
        return take(pending);
      }
      if (background == pendingAnalyses.end() &&
          analysisBudget.fits(charge(pending->second)))
        background = pending;
      ++entry;
    }
    if (background != pendingAnalyses.end()) {
      backgroundAnalyses.insert(background->first);
      std::erase(analysisOrder, background->first);
      return take(background);
    }
    return std::nullopt;
  }

  void runAnalysisWorker() {
    while (true) {
      AnalysisRequest request;
      {
        std::unique_lock lock(stateMutex);
        std::optional<AnalysisRequest> next;
        while (!stoppingAnalysis) {
          std::optional<SteadyClock::time_point> wake;
          next = takeNextAnalysisLocked(SteadyClock::now(), wake);
          if (next) {
            break;
          }
          if (wake) {
            analysisCondition.wait_until(lock, *wake);
          } else {
            analysisCondition.wait(lock);
          }
        }
        if (stoppingAnalysis) {
          if (next) {
            analysisBudget.release(next->admittedSourceBytes);
            activeAnalysisUris.erase(next->uri);
            activeAnalysisCancellations.erase(next->uri);
          }
          return;
        }
        request = std::move(*next);
      }
      const SteadyClock::time_point analysisStart = SteadyClock::now();

      // Driver resolution runs on the worker but outside the crash guard. The
      // guard remains the narrow compiler-only boundary documented in the LSP
      // architecture, and neither step holds shared state.
      GuardedAnalysis guarded;
      bool skippedFrontend = false;
      ProjectAnalysisInputs project;
      try {
        if (const std::optional<std::filesystem::path> path =
                filePathFromUri(request.uri)) {
          project = resolveProjectAnalysisInputs(
              *path, request.projectProfile, request.projectEnvironment,
              executionProfileOverride, rawPointerAuditOverride,
              errorLimitOverride, standardLibrary,
              request.inputs->sourceOverrides, request.cancellation.get());
        }
        // A change during project resolution can already have replaced
        // this open. Do not load its obsolete imports and parse the root.
        skippedFrontend = request.cancellation->load(std::memory_order_relaxed);
        if (!skippedFrontend)
          guarded = runIsolatedAnalysis(request, project);
      } catch (const std::exception &error) {
        guarded.status = GuardedAnalysisStatus::Failed;
        guarded.failure = error.what();
      } catch (...) {
        guarded.status = GuardedAnalysisStatus::Failed;
        guarded.failure = "unknown exception during project resolution";
      }
      const auto analysisDuration =
          std::chrono::duration_cast<std::chrono::microseconds>(
              SteadyClock::now() - analysisStart);
      // A newer edit stopped this analysis: its partial result is dropped and
      // the pending request for the newer text runs next.
      const bool superseded =
          skippedFrontend ||
          (guarded.status == GuardedAnalysisStatus::Completed &&
           guarded.analysis->frontend != nullptr &&
           guarded.analysis->frontend->cancelled);
      if (superseded && frontendTracePath) {
        if (skippedFrontend)
          recordFrontendWork("cancelled", request.uri, request.generation, 0,
                             {});
        else
          recordFrontendWork("cancelled", request.uri, request.generation,
                             guarded.analysis->frontendElapsedMicroseconds,
                             guarded.analysis->workMetrics);
      }
      switch (superseded ? GuardedAnalysisStatus::Failed : guarded.status) {
      case GuardedAnalysisStatus::Completed:
        if (frontendTracePath) {
          std::size_t retained = 0;
          {
            const std::lock_guard lock(stateMutex);
            retained = retainedFrontendCountLocked();
          }
          recordFrontendWork(
              "analysis", request.uri, request.generation,
              guarded.analysis->frontendElapsedMicroseconds,
              guarded.analysis->workMetrics, retained,
              guarded.analysis->frontend != nullptr &&
                  guarded.analysis->frontend->includeSuggestionsRequested,
              {}, guarded.analysis->mirSignatureOnlyFallback,
              guarded.analysis->frontendPasses, &*guarded.analysis,
              request.appliedPublishedFix && !fixedUpdateDebounce,
              request.inputs->traceId);
        }
        try {
          // Retain only the shared immutable frontend and small publication
          // metadata. Import discovery never mutates the published snapshot.
          const auto frontend = guarded.analysis->frontend;
          const auto adviceOptions = guarded.analysis->includeSuggestionOptions;
          publishAnalysis(request, std::move(*guarded.analysis));
          bool refresh = false;
          {
            const std::lock_guard lock(stateMutex);
            activeIncludeSuggestionUris.insert(request.uri);
            if (semanticTokenRefreshPending && pendingAnalyses.empty() &&
                activeAnalysisUris.size() ==
                    activeIncludeSuggestionUris.size()) {
              semanticTokenRefreshPending = false;
              refresh = true;
            }
          }
          if (refresh)
            requestSemanticTokenRefresh();
          if (frontend && adviceOptions &&
              !request.cancellation->load(std::memory_order_relaxed)) {
            enrichIncludeSuggestions(request, project, frontend,
                                     *adviceOptions);
          }
        } catch (const std::exception &error) {
          std::cerr << "LSP publication failed: " << error.what() << '\n';
          rejectPendingSemanticGeneration(request.uri, request.generation,
                                          -32603, "Internal error");
        } catch (...) {
          std::cerr << "LSP publication failed with an unknown exception\n";
          rejectPendingSemanticGeneration(request.uri, request.generation,
                                          -32603, "Internal error");
        }
        break;
      case GuardedAnalysisStatus::Failed:
        if (superseded)
          break;
        std::cerr << "LSP analysis failed: " << guarded.failure << '\n';
        rejectPendingSemanticGeneration(request.uri, request.generation, -32603,
                                        "Internal error");
        break;
      case GuardedAnalysisStatus::Crashed:
        std::cerr << "LSP analysis crashed; the document was skipped\n";
        rejectPendingSemanticGeneration(request.uri, request.generation, -32603,
                                        "Internal error");
        break;
      }

      bool sendRefresh = false;
      {
        const std::lock_guard lock(stateMutex);
        analysisBudget.release(request.admittedSourceBytes);
        activeAnalysisUris.erase(request.uri);
        trimSnapshotsLocked();
        activeIncludeSuggestionUris.erase(request.uri);
        activeAnalysisCancellations.erase(request.uri);
        // An interrupted background check keeps its inputs and generation.
        // A closing document or a superseding edit owns its own new request.
        const bool retryBackground =
            backgroundAnalyses.erase(request.uri) && superseded &&
            !stoppingAnalysis && documents.contains(request.uri) &&
            analysisGenerations.at(request.uri) == request.generation &&
            !pendingAnalyses.contains(request.uri);
        // The first edit has already waited for the interrupted open to
        // release its slot. Leave later edits and pinned delays alone.
        if (superseded && request.trigger == AnalysisTrigger::Opened &&
            !fixedUpdateDebounce) {
          auto pending = pendingAnalyses.find(request.uri);
          if (pending != pendingAnalyses.end() &&
              pending->second.trigger == AnalysisTrigger::DocumentChanged &&
              pending->second.singleLineProgressiveEdit &&
              pending->second.generation == request.generation + 1)
            pending->second.readyAt = SteadyClock::now();
        }
        // A stopped analysis's partial duration says nothing about the
        // document's cost.
        if (!superseded) {
          std::deque<std::chrono::microseconds> &history =
              analysisDurations[request.uri];
          history.push_back(analysisDuration);
          if (history.size() > analysisDurationHistory) {
            history.pop_front();
          }
        }
        if (retryBackground) {
          request.cancellation = std::make_shared<std::atomic<bool>>(false);
          analysisOrder.push_back(request.uri);
          pendingAnalyses.emplace(request.uri, std::move(request));
        }
        // One refresh per wave of dependency re-analyses, once the pool is
        // idle. Clients may answer a refresh by discarding and re-requesting
        // the tokens of every open document, so it is never sent per result.
        if (semanticTokenRefreshPending && pendingAnalyses.empty() &&
            activeAnalysisUris.size() == activeIncludeSuggestionUris.size()) {
          semanticTokenRefreshPending = false;
          sendRefresh = true;
        }
      }
      if (sendRefresh) {
        requestSemanticTokenRefresh();
      }
      // Wakes idle workers for a newer request of this document.
      analysisCondition.notify_all();
      // A waiting audit may start once nothing interactive is pending.
      auditCondition.notify_all();
    }
  }

  enum class GuardedAnalysisStatus {
    Completed,
    Failed,
    Crashed,
  };

  // Outcome of the isolated analysis step. Failures are returned as data so
  // that no exception has to travel out through LLVM's crash-recovery frame.
  struct GuardedAnalysis {
    std::unique_ptr<DocumentAnalysis> analysis;
    GuardedAnalysisStatus status = GuardedAnalysisStatus::Crashed;
    std::string failure;
  };

  GuardedAnalysis runIsolatedAnalysis(const AnalysisRequest &request,
                                      const ProjectAnalysisInputs &project) {
    const auto path = filePathFromUri(request.uri);
    const bool opening = request.trigger == AnalysisTrigger::Opened;
    if (request.audit ||
        (!opening && request.trigger != AnalysisTrigger::DocumentChanged &&
         !(request.trigger == AnalysisTrigger::DependencyChanged &&
           request.priorLookup)) ||
        !path || !project.configurationValid)
      return isolatedStep(
          [&] { return analyzeDocument(request, project, nullptr); });

    ParsedDocument parsed;
    auto syntax = isolatedStep(
        [&] { return parseDocument(*path, request, project, parsed); });
    if (syntax.status != GuardedAnalysisStatus::Completed)
      return syntax;
    if (!opening || progressiveOpenDiagnostics)
      publishSyntax(request, *syntax.analysis);

    // The compiler keeps running on its stack-sized worker. Only a finished,
    // independently owned hover or diagnostic packet crosses its crash
    // boundary. The publisher is bounded by the number of active open-file
    // analyses.
    std::atomic<bool> registrationReady{false};
    std::unique_ptr<DocumentAnalysis> registered;
    std::atomic<bool> ready{false};
    std::unique_ptr<DocumentAnalysis> checkpoint;
    std::string_view stageName;
    std::future<void> publisher;
    try {
      publisher = std::async(std::launch::async, [&] {
        registrationReady.wait(false, std::memory_order_acquire);
        if (registered)
          publishOpenFile(request, *registered, std::nullopt);
        ready.wait(false, std::memory_order_acquire);
        if (checkpoint)
          publishOpenFile(request, *checkpoint, stageName);
      });
    } catch (const std::system_error &) {
      return isolatedStep(
          [&] { return analyzeDocument(request, project, &parsed); });
    }
    const auto signalRegistration = [&] {
      registrationReady.store(true, std::memory_order_release);
      registrationReady.notify_one();
    };
    const auto signal = [&] {
      signalRegistration();
      ready.store(true, std::memory_order_release);
      ready.notify_one();
    };
    llvm::scope_exit wakeOnFailure(signal);
    auto full = isolatedStep([&] {
      return analyzeDocument(
          request, project, &parsed,
          [&](lang::Frontend::DiagnosticStage stage,
              const lang::FrontendResult &checked,
              const lang::SemanticModel &model,
              std::span<const lang::Diagnostic> diagnostics) {
            if (stage == lang::Frontend::DiagnosticStage::Registered) {
              if (opening &&
                  !registrationReady.load(std::memory_order_acquire)) {
                auto packet = std::make_unique<DocumentAnalysis>();
                packet->declarationHovers =
                    lang::LanguageQueries().registeredDeclarationHovers(checked,
                                                                        model);
                if (!packet->declarationHovers.empty()) {
                  packet->dependencies = syntax.analysis->dependencies;
                  registered = std::move(packet);
                }
              }
              signalRegistration();
              return;
            }
            if (checkpoint ||
                (stage == lang::Frontend::DiagnosticStage::Declaration &&
                 !progressiveOpenDiagnostics))
              return;
            auto packet = std::make_unique<DocumentAnalysis>();
            packet->rootPath = syntax.analysis->rootPath;
            collectDocumentDiagnostics(*packet, checked, project, request,
                                       diagnostics);
            const bool lookup =
                stage == lang::Frontend::DiagnosticStage::Lookup;
            const bool declaration =
                stage == lang::Frontend::DiagnosticStage::Declaration;
            if (declaration &&
                !std::ranges::any_of(
                    packet->diagnostics, [&](const LspDiagnostic &d) {
                      return d.uri == request.uri &&
                             d.diagnostic.severity ==
                                 lang::DiagnosticSeverity::Error;
                    }))
              return;
            if (!declaration && !lookup && checked.semanticValid) {
              packet->primaryClean = diagnostics.empty();
              packet->declarationHovers =
                  lang::LanguageQueries().declarationHovers(checked, model);
            }
            stageName =
                lookup && request.trigger == AnalysisTrigger::DependencyChanged
                    ? "callResolution"
                : lookup      ? "nameLookup"
                : declaration ? "declaration"
                              : "typeChecking";
            checkpoint = std::move(packet);
            signal();
          });
    });
    // Terminal parse/semantic limits, cancellation and crash recovery can
    // bypass the checkpoint. Join before the final publication or any retry.
    signal();
    wakeOnFailure.release();
    try {
      publisher.get();
    } catch (const std::exception &error) {
      std::cerr << "Open-file diagnostic publication failed: " << error.what()
                << '\n';
    }
    return full;
  }

  // A recovered signal abandons the compiler frame. Publication and server
  // locks belong between these steps, outside that frame.
  template <class Work> static GuardedAnalysis isolatedStep(Work work) {
    GuardedAnalysis result;
    // A signal may skip the inner frontend's request accounting guard.
    const lang::WorkContextScope workContext(lang::WorkContext{});
    const bool completed = lang::runGuarded([&] {
      try {
        result.analysis = std::make_unique<DocumentAnalysis>(work());
        result.status = GuardedAnalysisStatus::Completed;
      } catch (const std::exception &error) {
        result.status = GuardedAnalysisStatus::Failed;
        result.failure = error.what();
      } catch (...) {
        result.status = GuardedAnalysisStatus::Failed;
        result.failure = "unknown exception";
      }
    });
    if (!completed) {
      result.status = GuardedAnalysisStatus::Crashed;
      // The guarded frame was abandoned, possibly mid-construction. Running
      // destructors over torn state risks a second fault, so the partially
      // built analysis is deliberately leaked instead of freed.
      (void)result.analysis.release();
    }
    return result;
  }

  void enrichIncludeSuggestions(
      const AnalysisRequest &request, const ProjectAnalysisInputs &project,
      const std::shared_ptr<const lang::FrontendResult> &frontend,
      const lang::FrontendOptions &options) {
    const auto path = filePathFromUri(request.uri);
    if (!path)
      return;
    const auto start = SteadyClock::now();
    // The compiler owns candidate discovery and validation; the protocol owns
    // only scheduling and publication. As with primary analysis, no shared
    // server state is touched inside crash recovery.
    std::unique_ptr<lang::IncludeSuggestionResult> advice;
    // A signal may skip the inner frontend's request accounting guard.
    const lang::WorkContextScope workContext(lang::WorkContext{});
    const bool completed = lang::runGuarded([&] {
      try {
        advice = std::make_unique<lang::IncludeSuggestionResult>(
            lang::discoverIncludeSuggestions(
                *frontend, options, *path, {standardLibrary.prelude},
                request.inputs->sourceOverrides, {standardLibrary.root},
                project.packageSourceRoots));
      } catch (...) {
        advice.reset();
      }
    });
    if (!completed) {
      (void)advice.release();
      return;
    }
    if (frontendTracePath) {
      recordFrontendWork(advice && !advice->cancelled
                             ? "includeSuggestions"
                             : "includeSuggestionsCancelled",
                         request.uri, request.generation,
                         std::chrono::duration_cast<std::chrono::microseconds>(
                             SteadyClock::now() - start)
                             .count(),
                         {});
    }
    if (!advice || advice->cancelled ||
        request.cancellation->load(std::memory_order_relaxed))
      return;
    // Negative discovery keeps the already-published errors unchanged.
    // Avoid a second identical publication (and needless editor redraw).
    if (std::equal(advice->diagnostics.begin(), advice->diagnostics.end(),
                   frontend->diagnostics.begin(), frontend->diagnostics.end(),
                   [](const auto &left, const auto &right) {
                     return left.fixes.size() == right.fixes.size();
                   }))
      return;
    std::vector<LspDiagnostic> diagnostics;
    const auto rootPath = canonicalPath(*path).string();
    DiagnosticConverter projectMessages(project.sources, rootPath, request.uri,
                                        request.source);
    DiagnosticConverter adviceMessages(frontend->sources, rootPath, request.uri,
                                       request.source);
    for (const auto &diagnostic : project.diagnostics)
      diagnostics.push_back(projectMessages.convert(diagnostic));
    for (const auto &diagnostic : advice->diagnostics) {
      if (project.warnings.suppresses(diagnostic) ||
          project.packageWarnings.suppresses(diagnostic, frontend->sourceGraph))
        continue;
      diagnostics.push_back(adviceMessages.convert(diagnostic));
    }
    std::vector<DiagnosticPublication> publications;
    {
      const std::lock_guard lock(stateMutex);
      const auto snapshot = analysisSnapshots.find(request.uri);
      if (snapshot == analysisSnapshots.end() ||
          snapshot->second.generation != request.generation ||
          snapshot->second.frontend != frontend ||
          request.includeDiscoveryGeneration != includeDiscoveryGeneration)
        return;
      std::unordered_set<std::string> affected{request.uri};
      for (const auto &old : diagnosticsByRoot[request.uri])
        affected.insert(old.uri);
      for (auto &diagnostic : diagnostics) {
        affected.insert(diagnostic.uri);
        if (!diagnostic.fixes.empty())
          diagnostic.repairSnapshot =
              request.uri + ":" + std::to_string(request.generation);
      }
      diagnosticsByRoot[request.uri] = std::move(diagnostics);
      publications = publicationsForLocked(affected);
    }
    publish(std::move(publications));
  }

  // LSP diagnostics replace the whole list for a URI. Only withdraw
  // diagnostics this compiler stage can recompute. A later stage might
  // still have a borrow error, and its old range cannot be sent for new text.
  void publishSyntax(const AnalysisRequest &request,
                     const DocumentAnalysis &syntax) {
    const std::lock_guard publicationLock(analysisPublicationMutex);
    std::vector<DiagnosticPublication> publications;
    {
      const std::lock_guard lock(stateMutex);
      const auto generation = analysisGenerations.find(request.uri);
      if (generation == analysisGenerations.end() ||
          generation->second != request.generation ||
          !documents.contains(request.uri) ||
          !sourceInputsCurrentLocked(syntax.dependencies,
                                     request.inputs->documentGenerations,
                                     request.inputs->frontendSources))
        return;
      // The next primary analysis can take over a failing root. Retain
      // only the error list for exact undo while rebuilding that model.
      if (bodyBaseline && bodyBaseline->uri == request.uri &&
          bodyBaseline->rejectedSource && bodyBaseline->context &&
          !bodyCancellation) {
        auto replay = std::make_shared<BodyBaseline>(*bodyBaseline);
        replay->context.reset();
        retireSnapshotLocked(std::move(bodyBaseline));
        bodyBaseline = std::move(replay);
      }
      auto &previous = diagnosticsByRoot[request.uri];
      const auto syntaxOwned = [](const LspDiagnostic &d) {
        auto phase = d.diagnostic.phase;
        return phase == lang::DiagnosticPhase::Lexing ||
               phase == lang::DiagnosticPhase::Parsing ||
               phase == lang::DiagnosticPhase::SourceLoading;
      };
      const auto localSyntax = [&](const LspDiagnostic &d) {
        return d.uri == request.uri && syntaxOwned(d);
      };
      if ((!std::ranges::any_of(previous, localSyntax) &&
           !std::ranges::any_of(syntax.diagnostics, localSyntax)) ||
          std::ranges::any_of(previous, [&](const LspDiagnostic &d) {
            return d.uri == request.uri && !syntaxOwned(d) &&
                   *d.source != request.source;
          }))
        return;
      std::erase_if(previous, localSyntax);
      const auto firstNew = previous.size();
      for (const auto &diagnostic : syntax.diagnostics) {
        if (localSyntax(diagnostic))
          previous.push_back(diagnostic);
      }
      bindEarlyRepairs(std::span(previous).subspan(firstNew), request.uri,
                       request.generation, syntax.dependencies,
                       request.inputs->documentGenerations,
                       request.inputs->frontendSources);
      publications = publicationsForLocked({request.uri});
    }
    publish(std::move(publications),
            request.trigger == AnalysisTrigger::Opened ? "syntax" : "");
  }

  void publishOpenFile(const AnalysisRequest &request,
                       DocumentAnalysis &checked,
                       std::optional<std::string_view> diagnosticStage) {
    const std::lock_guard publicationLock(analysisPublicationMutex);
    std::vector<DiagnosticPublication> publications;
    std::vector<std::pair<JsonValue, lang::HoverInfo>> replies;
    {
      const std::lock_guard lock(stateMutex);
      const auto generation = analysisGenerations.find(request.uri);
      if (stoppingAnalysis || generation == analysisGenerations.end() ||
          generation->second != request.generation ||
          !documents.contains(request.uri) ||
          !sourceInputsCurrentLocked(checked.dependencies,
                                     request.inputs->documentGenerations,
                                     request.inputs->frontendSources))
        return;
      if (!checked.declarationHovers.empty()) {
        checkedDeclarations[request.uri] = {
            std::move(checked.declarationHovers), checked.dependencies,
            request.inputs->documentGenerations,
            request.inputs->frontendSources};
        for (auto it = pendingSemanticRequests.begin();
             it != pendingSemanticRequests.end();) {
          if (it->uri == request.uri && it->generation == request.generation &&
              it->kind == SemanticRequestKind::Hover) {
            if (auto hover = checkedHoverLocked(request.uri, &it->params,
                                                request.source)) {
              replies.emplace_back(it->id, std::move(*hover));
              it = pendingSemanticRequests.erase(it);
              continue;
            }
          }
          ++it;
        }
      }
      // A type-only context can help across a failed edit and repair. Once
      // the new root has passed primary checking, retire that old graph
      // before allocating HIR and MIR for the entire application.
      if (checked.primaryClean && bodyBaseline &&
          bodyBaseline->uri == request.uri && bodyBaseline->importedRejection)
        forgetBodyBaselineLocked();
      if (diagnosticStage && progressiveOpenDiagnostics) {
        auto &previous = diagnosticsByRoot[request.uri];
        const bool initial = request.trigger == AnalysisTrigger::Opened &&
                             !analysisSnapshots.contains(request.uri) &&
                             previous.empty();
        const bool lookup = *diagnosticStage == "nameLookup" ||
                            *diagnosticStage == "callResolution";
        // A verified spelling error may be replaced only by a fresh compiler
        // repair for the same edited token. A successful provisional lookup
        // alone cannot withdraw a verified finding.
        const bool replacedSpelling =
            lookup && request.editedRange && request.priorLookup &&
            request.priorLookup->localNameRepair &&
            std::ranges::any_of(checked.diagnostics, [&](const auto &d) {
              const auto &span = d.diagnostic.primary;
              return d.uri == request.uri && d.diagnostic.localNameRepair &&
                     span.start == request.editedRange->start &&
                     span.end == request.editedRange->end;
            });
        const bool confirmedRepair = lookup && request.editedRange &&
                                     request.editedRange->requiredLocal &&
                                     checked.diagnostics.empty();
        // Only a completed clean primary check can replace a previous
        // primary rejection. A Semantics phase tag alone is insufficient:
        // generic instantiation and MIR also produce semantic errors.
        const bool repairedPrimary =
            request.trigger == AnalysisTrigger::DocumentChanged &&
            checked.primaryClean && checked.diagnostics.empty() &&
            !previous.empty() && bodyBaseline &&
            bodyBaseline->uri == request.uri && bodyBaseline->context &&
            !bodyBaseline->importedRejection && !bodyBaseline->rejectedSource &&
            sourceInputsCurrentLocked(bodyBaseline->dependencies,
                                      bodyBaseline->documentGenerations,
                                      bodyBaseline->inputs) &&
            std::ranges::all_of(previous, [&](const LspDiagnostic &d) {
              return d.uri == request.uri && d.primaryError;
            });
        const auto owned = [&](const LspDiagnostic &d) {
          return repairedPrimary ||
                 (lookup && request.priorLookup &&
                  (d.provisionalLookup || replacedSpelling || confirmedRepair ||
                   (request.trigger == AnalysisTrigger::DependencyChanged &&
                    checked.diagnostics.empty())) &&
                  d.diagnostic == *request.priorLookup);
        };
        const auto currentRange = [&](const auto &location) {
          if (location.uri == request.uri)
            return *location.source == request.source;
          const auto dependency = checked.dependencies.find(location.uri);
          return dependency != checked.dependencies.end() &&
                 dependency->second == lang::sourceTextDigest(*location.source);
        };
        const bool compatible =
            std::ranges::all_of(previous, [&](const LspDiagnostic &d) {
              return owned(d) ||
                     (currentRange(d) &&
                      std::ranges::all_of(d.related, currentRange) &&
                      std::ranges::all_of(d.fixes, currentRange));
            });
        const bool editFinding =
            request.trigger == AnalysisTrigger::DocumentChanged &&
            std::ranges::any_of(checked.diagnostics,
                                [&](const LspDiagnostic &d) {
                                  return d.uri == request.uri &&
                                         (d.diagnostic.severity ==
                                              lang::DiagnosticSeverity::Error ||
                                          (d.diagnostic.severity ==
                                               lang::DiagnosticSeverity::Hint &&
                                           hasAvailableRepair(d)));
                                });
        // Removing a provisional finding requires a checked replacement for
        // that same occurrence. No other provider's evidence can be withdrawn.
        if (initial || (compatible && (editFinding ||
                                       std::ranges::any_of(previous, owned)))) {
          bool changed = std::erase_if(previous, owned) != 0;
          bindEarlyRepairs(checked.diagnostics, request.uri, request.generation,
                           checked.dependencies,
                           request.inputs->documentGenerations,
                           request.inputs->frontendSources);
          for (auto &d : checked.diagnostics) {
            if (d.uri != request.uri)
              continue;
            const auto existing = std::ranges::find(previous, d.diagnostic,
                                                    &LspDiagnostic::diagnostic);
            if (existing != previous.end()) {
              if (d.earlyRepairInputs &&
                  existing->repairSnapshot != d.repairSnapshot) {
                existing->earlyRepairInputs = std::move(d.earlyRepairInputs);
                existing->repairSnapshot = std::move(d.repairSnapshot);
                changed = true;
              }
              continue;
            }
            d.provisionalLookup = lookup;
            previous.push_back(std::move(d));
            changed = true;
          }
          if (initial || changed) {
            // An edit may arrive between the first visible finding and the
            // completed snapshot. Register its inputs now so the edit can
            // cancel this generation and immediately schedule its caller.
            if (initial)
              dependenciesByRoot[request.uri].insert(
                  checked.dependencies.begin(), checked.dependencies.end());
            publications = publicationsForLocked({request.uri});
          }
        }
      }
    }
    if (diagnosticStage)
      publish(std::move(publications), *diagnosticStage);
    for (const auto &[id, hover] : replies)
      sendHover(&id, SourcePositionIndex(request.source), hover);
  }

  void publishAnalysis(const AnalysisRequest &request,
                       DocumentAnalysis analysis) {
    std::vector<DiagnosticPublication> publications;
    std::optional<AnalysisRequest> retry;
    std::deque<PendingSemanticRequest> semanticRequests;
    std::optional<std::vector<SemanticToken>> heldTokens;
    AnalysisSnapshot published;
    bool auditScheduled = false;
    JsonArray generationWatchers;
    std::unique_lock publicationLock(analysisPublicationMutex);
    {
      const std::lock_guard lock(stateMutex);
      const auto generation = analysisGenerations.find(request.uri);
      if (generation == analysisGenerations.end() ||
          generation->second != request.generation ||
          !documents.contains(request.uri)) {
        return;
      }

      bool dependencyChanged =
          analysis.frontend && analysis.frontend->includeSuggestionsRequested &&
          request.includeDiscoveryGeneration != includeDiscoveryGeneration;
      dependencyChanged =
          dependencyChanged ||
          !sourceInputsCurrentLocked(analysis.dependencies,
                                     request.inputs->documentGenerations,
                                     request.inputs->frontendSources);
      if (dependencyChanged) {
        const auto version = documentVersions.find(request.uri);
        retry = makeAnalysisRequestLocked(
            request.uri,
            version == documentVersions.end()
                ? std::nullopt
                : std::optional<std::int64_t>(version->second),
            advanceAnalysisGenerationLocked(request.uri),
            AnalysisTrigger::DependencyChanged);
      } else {
        checkedDeclarations.erase(request.uri);
        for (const auto &[path, identity] : analysis.sourceIdentities) {
          frontendSnapshots.publish(path, identity);
        }
        std::unordered_set<std::string> affected{request.uri};
        if (const auto previous = diagnosticsByRoot.find(request.uri);
            previous != diagnosticsByRoot.end()) {
          for (const LspDiagnostic &diagnostic : previous->second) {
            affected.insert(diagnostic.uri);
          }
        }
        for (LspDiagnostic &diagnostic : analysis.diagnostics) {
          affected.insert(diagnostic.uri);
          if (!diagnostic.fixes.empty())
            diagnostic.repairSnapshot =
                request.uri + ":" + std::to_string(request.generation);
        }
        std::shared_ptr<const BodyBaseline> retainedBody;
        if (analysis.bodyContext && analysis.frontend &&
            std::ranges::none_of(analysis.diagnostics, [&](const auto &d) {
              return d.diagnostic.severity == lang::DiagnosticSeverity::Error &&
                     (!analysis.frontend->mirBorrowRejected ||
                      d.uri == request.uri);
            })) {
          if (bodyBaseline && bodyBaseline->uri == request.uri)
            forgetBodyBaselineLocked();
          retainedBody = std::make_shared<BodyBaseline>(BodyBaseline{
              analysis.frontend->mirBorrowRejected, request.uri,
              analysis.rootPath, std::move(analysis.bodyContext), nullptr,
              analysis.dependencies, request.inputs->documentGenerations,
              request.inputs->frontendSources, analysis.diagnostics});
        } else if (bodyBaseline && bodyBaseline->uri == request.uri &&
                   bodyBaseline->context) {
          bodyRecovery.reset();
          // The full frontend stops before MIR for a type error. Relinquish
          // imported findings it no longer published, then require exact
          // equality for every remaining diagnostic, as for a clean baseline.
          if (bodyBaseline->importedRejection &&
              std::ranges::all_of(analysis.diagnostics, [&](const auto &d) {
                return d.uri == request.uri;
              }))
            std::erase_if(lastBodyDiagnostics, [&](const auto &d) {
              return d.primary.source != bodyBaseline->path &&
                     d.severity == lang::DiagnosticSeverity::Error;
            });
          if (!std::ranges::equal(analysis.diagnostics, lastBodyDiagnostics, {},
                                  &LspDiagnostic::diagnostic)) {
            lastBodyDiagnostics.clear();
            lastBodyBorrowProof = false;
            if (analysis.frontend && analysis.frontend->sourceValid &&
                !analysis.frontend->syntaxValid &&
                !analysis.frontend->mirValid &&
                !analysis.frontend->mirBorrowRejected &&
                std::ranges::any_of(analysis.diagnostics,
                                    [](const auto &d) {
                                      return d.diagnostic.phase ==
                                             lang::DiagnosticPhase::Parsing;
                                    }) &&
                std::ranges::all_of(analysis.diagnostics, [&](const auto &d) {
                  return d.uri == request.uri;
                })) {
              BodyRecovery recovery{request.source, {}};
              for (const auto &diagnostic : analysis.diagnostics)
                recovery.diagnostics.push_back(diagnostic.diagnostic);
              bodyRecovery =
                  std::make_shared<const BodyRecovery>(std::move(recovery));
            }
          }
        }
        if (analysis.frontend && analysis.frontend->stoppedAtPrimaryCheck &&
            !analysis.frontend->hadSuppressedDiagnostics) {
          for (auto &d : analysis.diagnostics) {
            const auto phase = d.diagnostic.phase;
            d.primaryError =
                d.diagnostic.severity == lang::DiagnosticSeverity::Error &&
                (phase == lang::DiagnosticPhase::SourceLoading ||
                 phase == lang::DiagnosticPhase::Lexing ||
                 phase == lang::DiagnosticPhase::Parsing ||
                 phase == lang::DiagnosticPhase::Semantics ||
                 d.diagnostic.code == "GTI-D0002");
          }
        }
        if (!retainedBody && progressiveOpenDiagnostics && analysis.frontend &&
            analysis.frontend->sourceValid && analysis.frontend->syntaxValid &&
            (analysis.frontend->stoppedAtPrimaryCheck ||
             analysis.frontend->mirBorrowRejected) &&
            !analysis.frontend->hadSuppressedDiagnostics) {
          const auto error =
              std::ranges::find_if(analysis.diagnostics, [&](const auto &d) {
                return d.uri == request.uri &&
                       d.diagnostic.severity ==
                           lang::DiagnosticSeverity::Error &&
                       *d.source == request.source;
              });
          if (error != analysis.diagnostics.end())
            retainedBody = std::make_shared<BodyBaseline>(BodyBaseline{
                false, request.uri, analysis.rootPath,
                std::move(analysis.bodyContext), error->source,
                analysis.dependencies, request.inputs->documentGenerations,
                request.inputs->frontendSources, analysis.diagnostics});
        }
        diagnosticsByRoot[request.uri] = std::move(analysis.diagnostics);
        const auto rootDigest = lang::sourceTextDigest(request.source);
        // Recovery keeps one last-valid graph for unchanged root text, never
        // a growing union of previous invalid targets. Notification keys do
        // not authorize loading or retain any previous semantic output.
        if (analysis.frontend && analysis.frontend->sourceValid) {
          lastValidDependenciesByRoot[request.uri] = analysis.dependencies;
          dependencyRootDigests[request.uri] = rootDigest;
        } else if (dependencyRootDigests.contains(request.uri) &&
                   dependencyRootDigests.at(request.uri) == rootDigest) {
          for (const auto &[path, digest] :
               lastValidDependenciesByRoot[request.uri])
            analysis.dependencies.try_emplace(path, digest);
        } else {
          lastValidDependenciesByRoot.erase(request.uri);
          dependencyRootDigests.erase(request.uri);
        }
        // Generator data need not live under the workspace or have a GTI
        // suffix. Register only consumed paths, once per server session.
        if (analysis.frontend && watchedFilesDynamicRegistration) {
          for (const auto &input : analysis.frontend->generationMacroInputs) {
            const auto path = (input.root / input.path).generic_string();
            if (!watchedGenerationPaths.insert(path).second)
              continue;
            std::string literal;
            for (char c : path) {
              if (std::string_view("*?[]{}").find(c) != std::string_view::npos)
                literal += std::string("[") + c + "]";
              else
                literal += c;
            }
            generationWatchers.push_back(JsonObject{{"globPattern", literal}});
          }
        }
        dependenciesByRoot[request.uri] = std::move(analysis.dependencies);
        if (const auto audit = auditDiagnosticsByRoot.find(request.uri);
            audit != auditDiagnosticsByRoot.end() &&
            audit->second.generation != request.generation) {
          for (const LspDiagnostic &diagnostic : audit->second.diagnostics) {
            affected.insert(diagnostic.uri);
          }
          auditDiagnosticsByRoot.erase(audit);
        }
        if (const auto previous = analysisSnapshots.find(request.uri);
            previous != analysisSnapshots.end() && previous->second.frontend) {
          retireFrontendLocked(previous->second);
        }
        const bool includeSuggestionsRequested =
            analysis.frontend && analysis.frontend->includeSuggestionsRequested;
        analysisSnapshots[request.uri] = {
            .lastUse = ++snapshotUse,
            .loadedSourceBytes = analysis.workMetrics.sourceBytes,
            .generation = request.generation,
            .rootPath = std::move(analysis.rootPath),
            .frontend = std::move(analysis.frontend),
            .body = std::move(retainedBody),
            .includeSuggestionsRequested = includeSuggestionsRequested,
            .remainingCompleteMirEdits = analysis.remainingCompleteMirEdits};
        switch (request.trigger) {
        case AnalysisTrigger::Opened:
        case AnalysisTrigger::DocumentChanged:
          // The client re-requests tokens after its own edit; the entry was
          // already dropped when the text changed.
          semanticTokenCache.erase(request.uri);
          break;
        case AnalysisTrigger::DependencyChanged:
        case AnalysisTrigger::ProjectChanged:
          // The client holds tokens it has no reason to re-request. Keep
          // them so the comparison below can tell whether they changed.
          if (const auto held = semanticTokenCache.find(request.uri);
              held != semanticTokenCache.end()) {
            heldTokens = held->second.tokens;
            published = analysisSnapshots.at(request.uri);
          }
          break;
        }
        publications = publicationsForLocked(affected);
        for (auto pending = pendingSemanticRequests.begin();
             pending != pendingSemanticRequests.end();) {
          if (pending->uri != request.uri ||
              pending->generation != request.generation) {
            ++pending;
            continue;
          }
          semanticRequests.push_back(std::move(*pending));
          pending = pendingSemanticRequests.erase(pending);
        }
        if (analysis.auditAvailable && !stoppingAudit) {
          // The audit of this generation waits for the quiet period and an
          // idle pool; a newer generation replaces it before it starts.
          AnalysisRequest audit = request;
          audit.audit = true;
          audit.scheduledAt = SteadyClock::now();
          audit.readyAt = audit.scheduledAt + auditQuietPeriod;
          pendingAudits[request.uri] = std::move(audit);
          auditScheduled = true;
        }
      }
    }
    if (retry) {
      rejectPendingSemanticGeneration(request.uri, request.generation, -32801,
                                      "Content modified");
      scheduleAnalysis(std::move(*retry));
      return;
    }
    if (!generationWatchers.empty())
      registerFilePatterns("gti-generator-" +
                               std::to_string(nextServerRequestId.fetch_add(1)),
                           std::move(generationWatchers));
    publish(std::move(publications));
    publicationLock.unlock();
    dispatchSemanticRequests(std::move(semanticRequests));
    if (heldTokens) {
      reconcileHeldSemanticTokens(request, published, std::move(*heldTokens));
    }
    if (auditScheduled) {
      auditCondition.notify_all();
    }
  }

  // Takes the audit that may start now: the pool and completion worker are
  // idle, its quiet period has passed, and its generation is still the
  // document's current one. Stale audits are dropped here. Among several
  // ready audits the most recently scheduled runs first, so the document the
  // user is working in is audited before documents left behind.
  [[nodiscard]] std::optional<AnalysisRequest>
  takeNextAuditLocked(SteadyClock::time_point now,
                      std::optional<SteadyClock::time_point> &wake) {
    for (auto pending = pendingAudits.begin();
         pending != pendingAudits.end();) {
      const auto generation = analysisGenerations.find(pending->first);
      if (generation == analysisGenerations.end() ||
          generation->second != pending->second.generation ||
          !documents.contains(pending->first)) {
        pending = pendingAudits.erase(pending);
        continue;
      }
      ++pending;
    }
    const bool idle = pendingAnalyses.empty() && activeAnalysisUris.empty() &&
                      completionRequests.empty() && activeCompletions == 0;
    auto selected = pendingAudits.end();
    for (auto pending = pendingAudits.begin(); pending != pendingAudits.end();
         ++pending) {
      if (pending->second.readyAt > now) {
        if (!wake || pending->second.readyAt < *wake) {
          wake = pending->second.readyAt;
        }
        continue;
      }
      if (!idle) {
        // Woken again when the pool drains.
        continue;
      }
      if (selected == pendingAudits.end() ||
          pending->second.scheduledAt > selected->second.scheduledAt) {
        selected = pending;
      }
    }
    if (selected == pendingAudits.end()) {
      return std::nullopt;
    }
    AnalysisRequest request = std::move(selected->second);
    pendingAudits.erase(selected);
    return request;
  }

  // The raw-pointer audit is whole-program provenance analysis that the
  // compiler cannot interrupt, so it runs on its own worker, only when nothing
  // interactive is pending, and only on a generation the editor has settled
  // on. Its findings are published as an addition to that generation's
  // ordinary diagnostics and discarded if the document moved on meanwhile.
  void runAuditWorker() {
    while (true) {
      AnalysisRequest request;
      {
        std::unique_lock lock(stateMutex);
        std::optional<AnalysisRequest> next;
        while (!stoppingAudit) {
          std::optional<SteadyClock::time_point> wake;
          next = takeNextAuditLocked(SteadyClock::now(), wake);
          if (next) {
            break;
          }
          if (wake) {
            auditCondition.wait_until(lock, *wake);
          } else {
            auditCondition.wait(lock);
          }
        }
        if (stoppingAudit) {
          return;
        }
        request = std::move(*next);
        auditRunning = true;
      }

      GuardedAnalysis guarded;
      try {
        ProjectAnalysisInputs project;
        if (const std::optional<std::filesystem::path> path =
                filePathFromUri(request.uri)) {
          project = resolveProjectAnalysisInputs(
              *path, request.projectProfile, request.projectEnvironment,
              executionProfileOverride, rawPointerAuditOverride,
              errorLimitOverride, standardLibrary,
              request.inputs->sourceOverrides, request.cancellation.get());
        }
        guarded = runIsolatedAnalysis(request, project);
      } catch (const std::exception &error) {
        guarded.status = GuardedAnalysisStatus::Failed;
        guarded.failure = error.what();
      } catch (...) {
        guarded.status = GuardedAnalysisStatus::Failed;
        guarded.failure = "unknown exception during project resolution";
      }
      if (guarded.status == GuardedAnalysisStatus::Completed) {
        recordFrontendWork("audit", request.uri, request.generation,
                           guarded.analysis->frontendElapsedMicroseconds,
                           guarded.analysis->workMetrics);
        try {
          publishAudit(request, std::move(*guarded.analysis));
        } catch (const std::exception &error) {
          std::cerr << "LSP audit publication failed: " << error.what() << '\n';
        } catch (...) {
          std::cerr << "LSP audit publication failed with an unknown "
                       "exception\n";
        }
      } else if (guarded.status == GuardedAnalysisStatus::Failed) {
        std::cerr << "LSP audit failed: " << guarded.failure << '\n';
      } else {
        std::cerr << "LSP audit crashed; the document was skipped\n";
      }
      {
        const std::lock_guard lock(stateMutex);
        auditRunning = false;
      }
      auditCondition.notify_all();
    }
  }

  static std::string diagnosticIdentity(const LspDiagnostic &diagnostic) {
    const lang::SourceSpan &span = diagnostic.diagnostic.primary;
    return diagnostic.diagnostic.code + '\n' + diagnostic.uri + '\n' +
           std::to_string(span.start) + ':' + std::to_string(span.end) + '\n' +
           diagnosticMessage(diagnostic.diagnostic);
  }

  // Publishes the audit findings of a generation that is still current. The
  // audit analysis reports every diagnostic the ordinary one did; only the
  // additions are retained, so nothing is published twice and no list of
  // audit codes lives in the protocol layer.
  void publishAudit(const AnalysisRequest &request, DocumentAnalysis analysis) {
    std::vector<DiagnosticPublication> publications;
    {
      const std::lock_guard lock(stateMutex);
      // The whole-program result is not retained; the ordinary snapshot
      // already serves every query.
      if (analysis.frontend) {
        retireSnapshotLocked(std::move(analysis.frontend));
      }
      const auto generation = analysisGenerations.find(request.uri);
      const auto ordinary = diagnosticsByRoot.find(request.uri);
      if (generation == analysisGenerations.end() ||
          generation->second != request.generation ||
          !documents.contains(request.uri) ||
          ordinary == diagnosticsByRoot.end()) {
        return;
      }
      std::unordered_set<std::string> known;
      for (const LspDiagnostic &diagnostic : ordinary->second) {
        known.insert(diagnosticIdentity(diagnostic));
      }
      std::unordered_set<std::string> affected{request.uri};
      if (const auto previous = auditDiagnosticsByRoot.find(request.uri);
          previous != auditDiagnosticsByRoot.end()) {
        for (const LspDiagnostic &diagnostic : previous->second.diagnostics) {
          affected.insert(diagnostic.uri);
        }
      }
      AuditDiagnostics findings{.generation = request.generation};
      for (LspDiagnostic &diagnostic : analysis.diagnostics) {
        if (known.contains(diagnosticIdentity(diagnostic))) {
          continue;
        }
        affected.insert(diagnostic.uri);
        findings.diagnostics.push_back(std::move(diagnostic));
      }
      auditDiagnosticsByRoot[request.uri] = std::move(findings);
      publications = publicationsForLocked(affected);
    }
    publish(std::move(publications));
  }

  // A dependency or project change re-analysed a document whose client
  // already holds semantic tokens. Compute the new tokens off the protocol
  // thread and compare: unchanged tokens become the cache for the new
  // generation and need no client round trip; changed tokens request one
  // refresh once the pool is idle.
  void reconcileHeldSemanticTokens(const AnalysisRequest &request,
                                   const AnalysisSnapshot &snapshot,
                                   std::vector<SemanticToken> heldTokens) {
    if (snapshot.frontend == nullptr) {
      return;
    }
    const lang::SourceUnitId sourceUnit =
        snapshot.frontend->sourceGraph.sourceUnitForPath(snapshot.rootPath);
    std::vector<SemanticToken> tokens = collectSemanticTokens(
        request.source, snapshot.frontend.get(), sourceUnit);
    const std::lock_guard lock(stateMutex);
    const auto generation = analysisGenerations.find(request.uri);
    if (generation == analysisGenerations.end() ||
        generation->second != request.generation ||
        !documents.contains(request.uri)) {
      return;
    }
    if (tokens != heldTokens) {
      semanticTokenRefreshPending = true;
    }
    semanticTokenCache[request.uri] = {.generation = request.generation,
                                       .tokens = std::move(tokens)};
  }

  // Advances a root's analysis generation. Its retained snapshot can then no
  // longer serve any request, so the frontend result is released now rather
  // than when the replacement publishes. A shared-dependency edit otherwise
  // holds a stale and a new whole-program result for every dependant at once.
  std::uint64_t advanceAnalysisGenerationLocked(
      const std::string &uri,
      std::optional<std::string_view> edit = std::nullopt) {
    for (const auto &[id, active] : activeCompletionRequests) {
      if (active.request.uri == uri &&
          (!edit ||
           !lang::LanguageQueries::extendedQualifiedCompletionOffset(
               active.request.source, active.request.byteOffset, *edit)))
        active.request.cancellation->store(true, std::memory_order_relaxed);
    }
    // Includes close/reopen and project changes, not only ordinary edits.
    if (const auto running = activeAnalysisCancellations.find(uri);
        running != activeAnalysisCancellations.end())
      running->second->store(true, std::memory_order_relaxed);
    if (const auto snapshot = analysisSnapshots.find(uri);
        snapshot != analysisSnapshots.end() && snapshot->second.frontend) {
      // Select the edited root before retiring its graph. Publishing a
      // different document must not take ownership of this edit's errors.
      // Keep the earlier snapshot on exact undo. Otherwise roll forward
      // one failed version without displacing a usable semantic context.
      const bool keepPrior =
          edit && bodyBaseline && bodyBaseline->uri == uri &&
          snapshot->second.body && snapshot->second.body->rejectedSource &&
          (!bodyBaseline->rejectedSource ||
           *bodyBaseline->rejectedSource == *edit ||
           (bodyBaseline->context && !snapshot->second.body->context));
      if (edit && !keepPrior && snapshot->second.body &&
          snapshot->second.generation == analysisGenerations.at(uri)) {
        forgetBodyBaselineLocked();
        bodyBaseline = std::move(snapshot->second.body);
        for (const auto &d : bodyBaseline->diagnostics)
          lastBodyDiagnostics.push_back(d.diagnostic);
      }
      retireFrontendLocked(snapshot->second);
    }
    checkedDeclarations.erase(uri);
    return ++analysisGenerations[uri];
  }

  void retireFrontendLocked(AnalysisSnapshot &snapshot) {
    if (snapshot.body)
      retireSnapshotLocked(std::move(snapshot.body));
    retireSnapshotLocked(std::move(snapshot.frontend));
    snapshot.hoverSource.reset();
  }

  // Destroying a frontend graph is slow, so it happens on the reclamation
  // worker rather than on the protocol thread or under `stateMutex`. A
  // request still holding the result keeps it alive until it finishes.
  void retireSnapshotLocked(std::shared_ptr<const void> snapshot) {
    retiredSnapshots.push_back(std::move(snapshot));
    reclamationCondition.notify_one();
  }

  void runReclamationWorker() {
    while (true) {
      std::vector<std::shared_ptr<const void>> retired;
      {
        std::unique_lock lock(stateMutex);
        reclamationCondition.wait(lock, [this] {
          return stoppingReclamation || !retiredSnapshots.empty();
        });
        retired.swap(retiredSnapshots);
        if (retired.empty()) {
          return;
        }
      }
      retired.clear();
    }
  }

  // A snapshot whose standard-library prefix has no cached preamble is
  // analysed without one (bounded analysis) and hands the build here, so the
  // first diagnostics after opening a file or changing its imports do not
  // wait for a complete analysis of every library body. Later snapshots of
  // the same import graph adopt the preamble once it is stored. Builds run
  // one at a time, newest first; a queued build for the same prefix is
  // dropped, and the queue keeps only as many builds as the cache retains.
  void schedulePreambleBuild(std::shared_ptr<lang::SemanticPreambleBuild> build,
                             const std::string &uri,
                             std::uint64_t generation) const {
    {
      const std::lock_guard lock(stateMutex);
      if (stoppingPreambleWorker)
        return;
      if (runningPreambleBuild != nullptr &&
          runningPreambleBuild->key() == build->key())
        return;
      for (const PendingPreambleBuild &pending : pendingPreambleBuilds)
        if (pending.build->key() == build->key())
          return;
      pendingPreambleBuilds.push_back(
          PendingPreambleBuild{std::move(build), uri, generation});
      if (pendingPreambleBuilds.size() > maximumPendingPreambleBuilds)
        pendingPreambleBuilds.erase(pendingPreambleBuilds.begin());
    }
    preambleCondition.notify_one();
  }

  void runPreambleWorker() {
    while (true) {
      PendingPreambleBuild next;
      {
        std::unique_lock lock(stateMutex);
        preambleCondition.wait(lock, [this] {
          return stoppingPreambleWorker || !pendingPreambleBuilds.empty();
        });
        if (stoppingPreambleWorker)
          return;
        next = std::move(pendingPreambleBuilds.back());
        pendingPreambleBuilds.pop_back();
        runningPreambleBuild = next.build;
      }
      lang::FrontendWorkMetrics metrics;
      const auto start = std::chrono::steady_clock::now();
      try {
        (void)next.build->run(&cancelPreambleBuilds, &metrics);
      } catch (const std::exception &error) {
        std::cerr << "LSP preamble build failed: " << error.what() << '\n';
      } catch (...) {
        std::cerr << "LSP preamble build failed with an unknown exception\n";
      }
      recordFrontendWork(
          next.build->cancelled() ? "preamble-cancelled" : "preamble", next.uri,
          next.generation,
          static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::microseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count()),
          metrics);
      const std::lock_guard lock(stateMutex);
      runningPreambleBuild.reset();
    }
  }

  void stopPreambleWorker() {
    {
      const std::lock_guard lock(stateMutex);
      stoppingPreambleWorker = true;
      pendingPreambleBuilds.clear();
    }
    cancelPreambleBuilds.store(true, std::memory_order_relaxed);
    preambleCondition.notify_all();
    if (preambleWorker.joinable()) {
      preambleWorker.join();
    }
  }

  void stopReclamationWorker() {
    {
      const std::lock_guard lock(stateMutex);
      stoppingReclamation = true;
    }
    reclamationCondition.notify_all();
    if (reclamationWorker.joinable()) {
      reclamationWorker.join();
    }
  }

  // Keep full query graphs for the two most recently used documents. A
  // publication in progress still needs its graph to dispatch waiting reads.
  void trimSnapshotsLocked() {
    constexpr std::size_t maximumRetained = 2;
    for (auto count = retainedFrontendCountLocked(); count > maximumRetained;
         --count) {
      auto oldest = analysisSnapshots.end();
      for (auto it = analysisSnapshots.begin(); it != analysisSnapshots.end();
           ++it) {
        if (it->second.frontend && !activeAnalysisUris.contains(it->first) &&
            (oldest == analysisSnapshots.end() ||
             it->second.lastUse < oldest->second.lastUse))
          oldest = it;
      }
      if (oldest == analysisSnapshots.end())
        break;
      retireFrontendLocked(oldest->second);
      oldest->second.evicted = true;
    }
  }

  // Eviction preserves published diagnostics and their generation. Rebuild
  // only when a reader actually needs the graph, using current overlays.
  void restoreEvictedSnapshotLocked(const std::string &uri) {
    const auto found = analysisSnapshots.find(uri);
    if (found == analysisSnapshots.end() || !found->second.evicted ||
        found->second.generation != analysisGenerations.at(uri) ||
        pendingAnalyses.contains(uri) || activeAnalysisUris.contains(uri))
      return;
    const auto version = documentVersions.find(uri);
    auto request = makeAnalysisRequestLocked(
        uri,
        version == documentVersions.end()
            ? std::nullopt
            : std::optional<std::int64_t>(version->second),
        found->second.generation, AnalysisTrigger::ProjectChanged);
    request.scheduledAt = SteadyClock::now();
    analysisOrder.push_back(uri);
    pendingAnalyses.emplace(uri, std::move(request));
  }

  [[nodiscard]] std::size_t retainedFrontendCountLocked() const {
    return static_cast<std::size_t>(std::count_if(
        analysisSnapshots.begin(), analysisSnapshots.end(),
        [](const auto &entry) { return entry.second.frontend != nullptr; }));
  }

  void requestSemanticTokenRefresh() {
    if (!semanticTokenRefreshSupport) {
      return;
    }
    sendJson(JsonObject{{"jsonrpc", "2.0"},
                        {"id", nextServerRequestId.fetch_add(1)},
                        {"method", "workspace/semanticTokens/refresh"}});
  }

  std::string clientUriForKeyLocked(std::string_view key) const {
    const auto preferred = clientUris.find(std::string(key));
    return preferred == clientUris.end() ? std::string(key) : preferred->second;
  }

  void useClientUrisLocked(LspDiagnostic &diagnostic) const {
    diagnostic.uri = clientUriForKeyLocked(diagnostic.uri);
    for (LspRelatedDiagnostic &related : diagnostic.related) {
      related.uri = clientUriForKeyLocked(related.uri);
    }
    for (LspFixIt &fix : diagnostic.fixes) {
      fix.uri = clientUriForKeyLocked(fix.uri);
    }
  }

  std::vector<DiagnosticPublication>
  publicationsForLocked(const std::unordered_set<std::string> &uris) const {
    std::vector<DiagnosticPublication> publications;
    publications.reserve(uris.size());
    for (const std::string &uri : uris) {
      DiagnosticPublication publication{.uri = clientUriForKeyLocked(uri)};
      if (const auto version = documentVersions.find(uri);
          version != documentVersions.end()) {
        publication.version = version->second;
      }
      std::unordered_map<std::string, std::size_t> diagnosticIndexes;
      std::vector<std::string> roots;
      roots.reserve(diagnosticsByRoot.size());
      for (const auto &[root, _] : diagnosticsByRoot) {
        roots.push_back(root);
      }
      std::sort(roots.begin(), roots.end());
      // An open file's publication carries its current version, so it may
      // include only diagnostics computed from exactly that text. A root
      // awaiting re-analysis still contributes the diagnostics it placed in
      // files whose text has not changed since it read them.
      const auto openText = documents.find(uri);
      // Audit findings follow their root's ordinary diagnostics; they are
      // additions to the same generation and obey the same text rule.
      std::vector<const std::vector<LspDiagnostic> *> sets;
      for (const std::string &root : roots) {
        sets.push_back(&diagnosticsByRoot.at(root));
        // Findings belong to one analysis generation: a dependency or
        // project change may alter them even when this file's text did not
        // change, so they wait for the next audit rather than carrying over.
        const auto audit = auditDiagnosticsByRoot.find(root);
        const auto generation = analysisGenerations.find(root);
        if (audit != auditDiagnosticsByRoot.end() &&
            generation != analysisGenerations.end() &&
            audit->second.generation == generation->second) {
          sets.push_back(&audit->second.diagnostics);
        }
      }
      const std::string *comparedSource = nullptr;
      bool sourceMatches = false;
      for (const std::vector<LspDiagnostic> *diagnostics : sets) {
        for (const LspDiagnostic &diagnostic : *diagnostics) {
          if (diagnostic.uri != uri) {
            continue;
          }
          if (openText != documents.end()) {
            if (comparedSource != diagnostic.source.get()) {
              comparedSource = diagnostic.source.get();
              sourceMatches = *comparedSource == openText->second;
            }
            if (!sourceMatches)
              continue;
          }
          const lang::SourceSpan &span = diagnostic.diagnostic.primary;
          std::string key =
              diagnostic.diagnostic.code + '\n' +
              std::to_string(static_cast<int>(diagnostic.diagnostic.phase)) +
              ':' +
              std::to_string(static_cast<int>(diagnostic.diagnostic.severity)) +
              ':' + diagnostic.diagnostic.group + '\n' +
              std::to_string(span.start) + ':' + std::to_string(span.end) +
              '\n' + diagnosticMessage(diagnostic.diagnostic);
          for (const lang::DiagnosticTag tag : diagnostic.diagnostic.tags) {
            key += "\ntag:" + std::to_string(static_cast<int>(tag));
          }
          for (const LspFixIt &fix : diagnostic.fixes) {
            key += '\n' + fix.uri + ':' + std::to_string(fix.fix.span.start) +
                   ':' + std::to_string(fix.fix.span.end) + ':' +
                   fix.fix.replacement + ':' + fix.fix.message + ':' +
                   (fix.fix.preferred ? "preferred" : "nonpreferred") + ':' +
                   std::string(applicabilityName(fix.fix.applicability)) + ':' +
                   fix.fix.repairId;
          }
          const auto [found, inserted] =
              diagnosticIndexes.emplace(key, publication.diagnostics.size());
          if (inserted) {
            LspDiagnostic published = diagnostic;
            publication.diagnostics.push_back(std::move(published));
          } else {
            mergeDiagnosticRelatedInformation(
                publication.diagnostics[found->second], diagnostic);
          }
        }
      }
      for (LspDiagnostic &diagnostic : publication.diagnostics) {
        useClientUrisLocked(diagnostic);
      }
      publications.push_back(std::move(publication));
    }
    return publications;
  }

  void publish(std::vector<DiagnosticPublication> publications,
               std::string_view stage = {}) const {
    for (const DiagnosticPublication &publication : publications) {
      JsonArray diagnostics;
      diagnostics.reserve(publication.diagnostics.size());
      for (const LspDiagnostic &diagnostic : publication.diagnostics) {
        diagnostics.push_back(
            diagnosticJson(diagnostic, diagnosticRelatedInformation,
                           diagnosticData, codeActionLiterals,
                           diagnosticUnnecessaryTag, diagnosticDeprecatedTag));
        appendMacroBodyCompanions(diagnostics, publication.uri, diagnostic);
      }
      publishDiagnostics(publication.uri, std::move(diagnostics),
                         publication.version, stage);
    }
  }

  // A diagnostic raised inside a macro body is reported at the invocation,
  // where its arguments come from; the body location is related information.
  // Editors that do not draw related information would show nothing at the
  // offending line, so a body in the published document also receives an
  // informational companion pointing back at the invocation (issue #265).
  static void appendMacroBodyCompanions(JsonArray &diagnostics,
                                        const std::string &uri,
                                        const LspDiagnostic &published) {
    if (published.diagnostic.severity != lang::DiagnosticSeverity::Error)
      return;
    constexpr std::string_view marker = "In the body of macro ";
    for (const LspRelatedDiagnostic &related : published.related) {
      if (related.uri != uri ||
          !std::string_view(related.related.message).starts_with(marker))
        continue;
      JsonObject companion{{"range", diagnosticRangeJson(related.range)},
                           {"severity", 3},
                           {"source", std::string(diagnosticSource)},
                           {"message", "A macro expansion fails here: " +
                                           published.diagnostic.message}};
      if (!published.diagnostic.code.empty())
        companion["code"] = published.diagnostic.code;
      companion["relatedInformation"] = JsonArray{JsonObject{
          {"location",
           JsonObject{{"uri", published.uri},
                      {"range", diagnosticRangeJson(published.range)}}},
          {"message", "The macro is expanded here."}}};
      diagnostics.push_back(std::move(companion));
    }
  }

  static void
  publishDiagnostics(const std::string &uri, JsonArray diagnostics,
                     std::optional<std::int64_t> version = std::nullopt,
                     std::string_view stage = {}) {
    JsonObject params{{"uri", uri}, {"diagnostics", std::move(diagnostics)}};
    if (!stage.empty())
      params["gtiDiagnosticStage"] = std::string(stage);
    if (version) {
      params["version"] = *version;
    }
    sendJson(JsonObject{{"jsonrpc", "2.0"},
                        {"method", "textDocument/publishDiagnostics"},
                        {"params", std::move(params)}});
  }

  // `retainedFrontends` is the number of published snapshots still holding a
  // whole-program result when an analysis finished, before it publishes.
  void recordFrontendWork(
      std::string_view kind, std::string_view uri, std::uint64_t generation,
      std::uint64_t elapsedMicroseconds,
      const lang::FrontendWorkMetrics &metrics,
      std::optional<std::size_t> retainedFrontends = std::nullopt,
      bool includeSuggestionsRequested = false, std::string_view requestId = {},
      bool mirSignatureOnlyFallback = false, unsigned frontendPasses = 0,
      const DocumentAnalysis *analysis = nullptr, bool expeditedFix = false,
      std::uint64_t inputSnapshot = 0) const {
    if (!frontendTracePath) {
      return;
    }
    const auto programWork = [&](lang::WorkCategory category) {
      using lang::WorkKind;
      const auto &counts = metrics.programWork[category];
      const auto count = [&](WorkKind field) {
        return static_cast<std::int64_t>(counts[field]);
      };
      JsonObject work{{"analysed", count(WorkKind::SemanticFunctionBody)},
                      {"generic", count(WorkKind::SemanticFunctionInstance)},
                      {"hir", count(WorkKind::HirFunction)},
                      {"mir", count(WorkKind::MirBody)},
                      {"passes", count(WorkKind::MirProgramRound)},
                      {"checked", count(WorkKind::MirBodyVerification)}};
      if (category != lang::WorkCategory::Application) {
        work["attempts"] = count(WorkKind::PreparationAttempt);
        work["prepared"] = count(WorkKind::Prepared);
        work["executions"] = count(WorkKind::Execution);
        work["replays"] = count(WorkKind::Replay);
        work["prepareUs"] = count(WorkKind::PrepareNanoseconds) / 1000;
        work["executeUs"] = count(WorkKind::ExecuteNanoseconds) / 1000;
        work["replayUs"] = count(WorkKind::ReplayNanoseconds) / 1000;
      }
      if (category == lang::WorkCategory::Macro) {
        work["memoryHits"] = count(WorkKind::MemoryHits);
        work["proofHits"] = count(WorkKind::ProofHits);
        work["proofUs"] = count(WorkKind::ProofNanoseconds) / 1000;
        work["plans"] = count(WorkKind::NativePlans);
        work["planUs"] = count(WorkKind::PlanNanoseconds) / 1000;
        work["images"] = count(WorkKind::NativeImages);
        work["imageUs"] = count(WorkKind::ImageNanoseconds) / 1000;
      }
      return work;
    };
    JsonObject record{
        {"schema", 1},
        {"kind", std::string(kind)},
        {"uri", std::string(uri)},
        {"macroWork", programWork(lang::WorkCategory::Macro)},
        {"constantWork", programWork(lang::WorkCategory::Constant)},
        {"applicationWork", programWork(lang::WorkCategory::Application)},
        {"generation", static_cast<std::int64_t>(generation)},
        {"elapsedMicroseconds", static_cast<std::int64_t>(elapsedMicroseconds)},
        // Monotonic time since server start, so concurrent work can be
        // ordered: the work ran over [finished - elapsed, finished].
        {"finishedMicroseconds",
         static_cast<std::int64_t>(
             std::chrono::duration_cast<std::chrono::microseconds>(
                 std::chrono::steady_clock::now() - serverStart)
                 .count())},
        {"sourceBytes", static_cast<std::int64_t>(metrics.sourceBytes)},
        {"sourceLoadMicroseconds",
         static_cast<std::int64_t>(metrics.sourceLoadMicroseconds)},
        {"processedSourceUnitReplays",
         static_cast<std::int64_t>(metrics.processedSourceUnitReplays)},
        {"lexMicroseconds", static_cast<std::int64_t>(metrics.lexMicroseconds)},
        {"parseMicroseconds",
         static_cast<std::int64_t>(metrics.parseMicroseconds)},
        {"semanticMicroseconds",
         static_cast<std::int64_t>(metrics.semanticMicroseconds)},
        {"semanticRegistrationMicroseconds",
         static_cast<std::int64_t>(metrics.semanticRegistrationMicroseconds)},
        {"semanticBodyMicroseconds",
         static_cast<std::int64_t>(metrics.semanticBodyMicroseconds)},
        {"semanticTrustedBodyMicroseconds",
         static_cast<std::int64_t>(metrics.semanticTrustedBodyMicroseconds)},
        {"proceduralExecutions",
         static_cast<std::int64_t>(metrics.proceduralExecutions)},
        {"proceduralExpansionReuses",
         static_cast<std::int64_t>(metrics.proceduralExpansionReuses)},
        {"proceduralClosureReuses",
         static_cast<std::int64_t>(metrics.proceduralClosureReuses)},
        {"semanticApplicationBodyMicroseconds",
         static_cast<std::int64_t>(
             metrics.semanticApplicationBodyMicroseconds)},
        {"semanticFinalizationMicroseconds",
         static_cast<std::int64_t>(metrics.semanticFinalizationMicroseconds)},
        {"semanticDeferredBodies",
         static_cast<std::int64_t>(metrics.semanticDeferredBodies)},
        {"semanticAnalyzedDeferredBodies",
         static_cast<std::int64_t>(metrics.semanticAnalyzedDeferredBodies)},
        {"semanticDemandRounds",
         static_cast<std::int64_t>(metrics.semanticDemandRounds)},
        {"semanticDemandFallbacks",
         static_cast<std::int64_t>(metrics.semanticDemandFallbacks)},
        {"semanticLateDemandBodies",
         static_cast<std::int64_t>(metrics.semanticLateDemandBodies)},
        {"hirOmittedInstanceBodies",
         static_cast<std::int64_t>(metrics.hirOmittedInstanceBodies)},
        {"mirSignatureOnlyFallback", mirSignatureOnlyFallback},
        {"semanticLateDemandMicroseconds",
         static_cast<std::int64_t>(metrics.semanticLateDemandMicroseconds)},
        {"hirMicroseconds", static_cast<std::int64_t>(metrics.hirMicroseconds)},
        {"hirBodyReuses", static_cast<std::int64_t>(metrics.hirBodyReuses)},
        {"hirFunctionInstances",
         static_cast<std::int64_t>(metrics.hirFunctionInstances)},
        {"mirMicroseconds", static_cast<std::int64_t>(metrics.mirMicroseconds)},
        {"mirRoundBodyLowerings",
         static_cast<std::int64_t>(metrics.mirRoundBodyLowerings)},
        {"mirRoundBodyReuses",
         static_cast<std::int64_t>(metrics.mirRoundBodyReuses)},
        {"mirDominanceReuses",
         static_cast<std::int64_t>(metrics.mirDominanceReuses)},
        {"mirBoundaryQueries",
         static_cast<std::int64_t>(metrics.mirBoundaryQueries)},
        {"mirBoundaryReuses",
         static_cast<std::int64_t>(metrics.mirBoundaryReuses)},
        {"includeSuggestionsRequested", includeSuggestionsRequested},
        {"preambleBuilds",
         static_cast<std::int64_t>(metrics.semanticPreambleBuilds)},
        {"preambleDeferrals",
         static_cast<std::int64_t>(metrics.semanticPreambleDeferrals)},
        {"preambleBuildMicroseconds",
         static_cast<std::int64_t>(metrics.semanticPreambleBuildMicroseconds)},
        {"preambleAdoptions",
         static_cast<std::int64_t>(metrics.semanticPreambleAdoptions)},
        {"preambleAdoptMicroseconds",
         static_cast<std::int64_t>(metrics.semanticPreambleAdoptMicroseconds)},
        {"preambleBodies",
         static_cast<std::int64_t>(metrics.semanticPreambleBodies)},
        {"preambleReachedBodies",
         static_cast<std::int64_t>(metrics.semanticPreambleReachedBodies)},
        {"applicationBodyHits",
         static_cast<std::int64_t>(metrics.applicationBodyHits)},
        {"applicationInstanceBodyHits",
         static_cast<std::int64_t>(metrics.applicationInstanceBodyHits)},
        {"instanceFunctionAnalyses",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::SemanticFunctionInstance])},
        {"instanceEffectRequests",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceEffectRequests])},
        {"instanceProviderRequests",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceProviderRequests])},
        {"instanceUniqueRequests",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceUniqueRequests])},
        {"instanceRepeatedRequests",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceRepeatedRequests])},
        {"instanceUntrackedRequests",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceUntrackedRequests])},
        {"instanceUnavailable",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceUnavailable])},
        {"instanceIneligible",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceIneligible])},
        {"instanceCold",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceCold])},
        {"instanceRejected",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceRejected])},
        {"instanceLocalHits",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceLocalHits])},
        {"instanceSessionHits",
         static_cast<std::int64_t>(
             metrics.instanceWork[lang::WorkKind::InstanceSessionHits])},
        {"instanceDemandFallbacks",
         static_cast<std::int64_t>(metrics.semanticDemandFallbacks)},
        {"instanceReuseHits",
         static_cast<std::int64_t>(metrics.semanticInstanceReuseHits)},
        {"instanceReuseMisses",
         static_cast<std::int64_t>(metrics.semanticInstanceReuseMisses)},
        {"instanceReuseRejected",
         static_cast<std::int64_t>(metrics.semanticInstanceReuseRejected)},
        {"instanceReuseIneligible",
         static_cast<std::int64_t>(metrics.semanticInstanceReuseIneligible)},
        {"instanceReuseStores",
         static_cast<std::int64_t>(metrics.semanticInstanceReuseStores)},
        {"instanceReuseMicroseconds",
         static_cast<std::int64_t>(metrics.semanticInstanceReuseMicroseconds)},
        {"conceptProofReuses",
         static_cast<std::int64_t>(metrics.semanticConceptProofReuses)},
        {"conceptProofRecords",
         static_cast<std::int64_t>(metrics.semanticConceptProofRecords)},
        {"effectQueryReuses",
         static_cast<std::int64_t>(metrics.semanticEffectQueryReuses)},
        {"effectQueryRecords",
         static_cast<std::int64_t>(metrics.semanticEffectQueryRecords)},
        {"semanticBorrowSummaryCandidateInspections",
         static_cast<std::int64_t>(
             metrics.semanticBorrowSummaryCandidateInspections)},
        {"semanticBorrowSummaryFunctions",
         static_cast<std::int64_t>(metrics.semanticBorrowSummaryFunctions)},
        {"loadedUnits", stringArray(metrics.loadedUnits)},
        {"lexedUnits", stringArray(metrics.lexedUnits)},
        {"parsedUnits", stringArray(metrics.parsedUnits)},
        {"semanticallyAnalyzedUnits",
         stringArray(metrics.semanticallyAnalyzedUnits)},
        {"lexCacheHits", stringArray(metrics.lexCacheHits)},
        {"parseCacheHits", stringArray(metrics.parseCacheHits)},
    };
    const lang::FrontendCacheStats cacheStats =
        frontendSnapshots.cache()->stats();
    record["cache"] = JsonObject{
        {"entries", static_cast<std::int64_t>(cacheStats.entries)},
        {"estimatedBytes",
         static_cast<std::int64_t>(cacheStats.estimatedBytes)},
        {"maximumEntries",
         static_cast<std::int64_t>(cacheStats.limits.maximumEntries)},
        {"maximumEstimatedBytes",
         static_cast<std::int64_t>(cacheStats.limits.maximumEstimatedBytes)}};
    const lang::SemanticPreambleCacheStats preambleStats =
        frontendSnapshots.preambleCache()->stats();
    record["preambleCache"] = JsonObject{
        {"entries", static_cast<std::int64_t>(preambleStats.entries)},
        {"hits", static_cast<std::int64_t>(preambleStats.hits)},
        {"misses", static_cast<std::int64_t>(preambleStats.misses)},
        {"stores", static_cast<std::int64_t>(preambleStats.stores)},
        {"maximumEntries",
         static_cast<std::int64_t>(preambleStats.limits.maximumEntries)}};
    const lang::InstanceAnalysisCacheStats instanceStats =
        frontendSnapshots.instanceCache()->stats();
    record["instanceCache"] = JsonObject{
        {"entries", static_cast<std::int64_t>(instanceStats.entries)},
        {"estimatedBytes",
         static_cast<std::int64_t>(instanceStats.estimatedBytes)},
        {"generations", static_cast<std::int64_t>(instanceStats.generations)},
        {"maximumEntries",
         static_cast<std::int64_t>(instanceStats.limits.maximumEntries)},
        {"maximumEstimatedBytes",
         static_cast<std::int64_t>(
             instanceStats.limits.maximumEstimatedBytes)}};
    if (inputSnapshot)
      record["inputSnapshot"] = static_cast<std::int64_t>(inputSnapshot);
    if (analysis) {
      std::unordered_set<const std::string *> buffers;
      for (const auto &diagnostic : analysis->diagnostics) {
        buffers.insert(diagnostic.source.get());
        for (const auto &related : diagnostic.related)
          buffers.insert(related.source.get());
        for (const auto &fix : diagnostic.fixes)
          buffers.insert(fix.source.get());
      }
      record["expeditedFix"] = expeditedFix;
      record["diagnosticSourceBuffers"] =
          static_cast<std::int64_t>(buffers.size());
      if (analysis->frontend) {
        record["mirVerified"] = analysis->frontend->mirValid;
        record["frontendDiagnosticCount"] =
            static_cast<std::int64_t>(analysis->frontend->diagnostics.size());
      }
    }
    if (retainedFrontends) {
      record["retainedFrontends"] =
          static_cast<std::int64_t>(*retainedFrontends);
    }
    if (!requestId.empty())
      record["requestId"] = std::string(requestId);
    if (analysis)
      record["preambleAtRegistration"] = analysis->preambleAtRegistration;
    if (frontendPasses != 0)
      record["frontendPasses"] = static_cast<std::int64_t>(frontendPasses);
    const std::string encoded =
        llvm::formatv("{0}", JsonValue(std::move(record))).str();
    const std::lock_guard lock(frontendTraceMutex);
    std::ofstream output(*frontendTracePath, std::ios::app);
    if (output) {
      output << encoded << '\n';
    }
  }

  void stopCompletionWorker() {
    std::deque<CompletionRequest> abandoned;
    {
      const std::lock_guard lock(stateMutex);
      if (stoppingCompletion) {
        return;
      }
      stoppingCompletion = true;
      for (const auto &[id, active] : activeCompletionRequests) {
        canceledRequests.insert(id);
        active.request.cancellation->store(true, std::memory_order_relaxed);
      }
      abandoned.swap(completionRequests);
    }
    for (const CompletionRequest &request : abandoned)
      sendJson(errorResponse(request.id, -32800, "Server shutting down"));
    completionCondition.notify_all();
    if (completionWorker.joinable()) {
      completionWorker.join();
    }
  }

  void stopAnalysisWorker() {
    std::deque<PendingSemanticRequest> abandoned;
    {
      const std::lock_guard lock(stateMutex);
      if (stoppingAnalysis) {
        return;
      }
      stoppingAnalysis = true;
      cancelBodyQueryLocked();
      for (const auto &[uri, cancellation] : activeAnalysisCancellations)
        cancellation->store(true, std::memory_order_relaxed);
      pendingAnalyses.clear();
      analysisOrder.clear();
      abandoned.swap(pendingSemanticRequests);
    }
    for (const PendingSemanticRequest &request : abandoned)
      sendJson(errorResponse(request.id, -32800, "Server shutting down"));
    analysisCondition.notify_all();
    bodyCondition.notify_all();
    if (bodyWorker.joinable())
      bodyWorker.join();
    for (llvm::thread &worker : analysisWorkers) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }

  // Returns false when an audit is still running inside the compiler; the
  // caller then must not wait for it (see `exitProcess`).
  [[nodiscard]] bool stopAuditWorker() {
    bool running = false;
    {
      const std::lock_guard lock(stateMutex);
      stoppingAudit = true;
      pendingAudits.clear();
      running = auditRunning;
    }
    auditCondition.notify_all();
    if (running) {
      return false;
    }
    if (auditWorker.joinable()) {
      auditWorker.join();
    }
    return true;
  }

  lang::StandardLibraryLayout standardLibrary;
  std::optional<lang::ExecutionProfile> executionProfileOverride;
  std::optional<lang::RawPointerAuditMode> rawPointerAuditOverride;
  std::optional<std::size_t> errorLimitOverride;
  // Protected by stateMutex; workers consume only their captured request value.
  std::optional<std::string> projectProfile;
  std::optional<std::string> projectEnvironment;
  std::optional<std::filesystem::path> frontendTracePath;
  const std::chrono::steady_clock::time_point serverStart =
      std::chrono::steady_clock::now();
  mutable std::mutex frontendTraceMutex;
  lang::lsp::FrontendSnapshotState frontendSnapshots;
  mutable std::mutex stateMutex;
  std::condition_variable analysisCondition;
  // A single foreground lane and one verified baseline bound the additional
  // memory independently of the number of open translation units.
  std::shared_ptr<const BodyBaseline> bodyBaseline;
  // At most one failed source and its published diagnostics. No second
  // semantic snapshot is retained for checking ownership on a later edit.
  struct BodyRecovery {
    std::string source;
    std::vector<lang::Diagnostic> diagnostics;
  };
  std::shared_ptr<const BodyRecovery> bodyRecovery;
  bool lastBodyBorrowProof = false;
  std::vector<lang::Diagnostic> lastBodyDiagnostics;
  struct BodyEdit {
    std::string uri;
    std::string source;
    std::uint64_t generation;
    std::shared_ptr<std::atomic<bool>> cancellation;
  };
  std::optional<BodyEdit> pendingBodyQuery;
  std::shared_ptr<std::atomic<bool>> bodyCancellation;
  // Both providers commit and send a document's publications in order.
  // Protocol I/O holds no state lock.
  std::mutex analysisPublicationMutex;
  std::condition_variable bodyCondition;
  std::condition_variable reclamationCondition;
  std::condition_variable completionCondition;
  std::unordered_map<std::string, std::string> clientUris;
  std::unordered_map<std::string, std::unordered_set<std::string>>
      openClientUris;
  std::unordered_map<std::string, std::string> documents;
  std::unordered_map<std::string, std::optional<std::uint64_t>>
      savedModuleHeaders;
  std::unordered_map<std::string, std::int64_t> documentVersions;
  std::unordered_map<std::string, std::vector<LspDiagnostic>> diagnosticsByRoot;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, std::uint64_t>>
      dependenciesByRoot;
  std::unordered_map<std::string, std::uint64_t> dependencyRootDigests;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, std::uint64_t>>
      lastValidDependenciesByRoot;
  std::unordered_map<std::string, std::uint64_t> analysisGenerations;
  // Advances only when an open document's own text or overlay presence
  // changes (open, change, close). Analysis generations also advance when a
  // document is merely re-analysed because a dependency changed; using those
  // for dependency staleness made each publication along an include chain
  // invalidate every dependant above it.
  std::unordered_map<std::string, std::uint64_t> contentGenerations;
  // Only ordinary edits to the current completion document can share a
  // qualified candidate set. Close/reopen, project invalidation, source
  // changes elsewhere and switching the requested document end that session.
  std::string completionEntryPath;
  std::uint64_t completionInputGeneration = 0;
  std::uint64_t analysisInputTraceId = 0;
  std::uint64_t includeDiscoveryGeneration = 0;
  std::uint64_t snapshotUse = 0;
  std::unordered_map<std::string, AnalysisSnapshot> analysisSnapshots;
  std::unordered_map<std::string, CachedSemanticTokens> semanticTokenCache;
  std::unordered_map<std::string, AnalysisRequest> pendingAnalyses;
  std::deque<std::string> analysisOrder;
  // Recent wall-clock analysis durations per document, newest last; they size
  // that document's update debounce.
  std::unordered_map<std::string, std::deque<std::chrono::microseconds>>
      analysisDurations;
  const std::optional<std::chrono::microseconds> fixedUpdateDebounce =
      fixedUpdateDebounceFromEnvironment();
  // Set when a dependency or project re-analysis changed tokens a client
  // holds; cleared when the one refresh for that wave is sent.
  bool semanticTokenRefreshPending = false;
  // Background raw-pointer audits; see `runAuditWorker`.
  struct AuditDiagnostics {
    std::uint64_t generation = 0;
    std::vector<LspDiagnostic> diagnostics;
  };
  std::condition_variable auditCondition;
  std::unordered_map<std::string, AnalysisRequest> pendingAudits;
  std::unordered_map<std::string, AuditDiagnostics> auditDiagnosticsByRoot;
  const std::chrono::milliseconds auditQuietPeriod =
      auditQuietPeriodFromEnvironment();
  bool stoppingAudit = false;
  bool auditRunning = false;
  std::deque<CompletionRequest> completionRequests;
  std::unordered_map<std::string, CheckedDeclarations> checkedDeclarations;
  std::deque<PendingSemanticRequest> pendingSemanticRequests;
  std::unordered_map<std::string, ActiveCompletionRequest>
      activeCompletionRequests;
  std::unordered_set<std::string> canceledRequests;
  // Open files whose text is not what is on disk; see noteSavedLocked.
  std::unordered_set<std::string> unsavedDocuments;
  lang::lsp::AnalysisBudget analysisBudget;
  std::unordered_set<std::string> backgroundAnalyses;
  // Documents whose analysis is running on a pool worker.
  std::unordered_set<std::string> activeAnalysisUris;
  // Roots whose semantic publication is complete; import advice may still run.
  std::unordered_set<std::string> activeIncludeSuggestionUris;
  // The cancellation flag of each document's running analysis.
  std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>>
      activeAnalysisCancellations;
  std::size_t activeCompletions = 0;
  bool stoppingAnalysis = false;
  bool stoppingReclamation = false;
  struct PendingPreambleBuild {
    std::shared_ptr<lang::SemanticPreambleBuild> build;
    std::string uri;
    std::uint64_t generation = 0;
  };
  static constexpr std::size_t maximumPendingPreambleBuilds = 4;
  // Analysis (a const query of the server) schedules builds, so the queue is
  // mutable like `stateMutex`, which guards it.
  mutable std::condition_variable preambleCondition;
  bool stoppingPreambleWorker = false;
  std::atomic<bool> cancelPreambleBuilds{false};
  mutable std::vector<PendingPreambleBuild> pendingPreambleBuilds;
  mutable std::shared_ptr<lang::SemanticPreambleBuild> runningPreambleBuild;
  std::vector<std::shared_ptr<const void>> retiredSnapshots;
  bool stoppingCompletion = false;
  bool shutdownRequested = false;
  bool markdownHover = false;
  bool markdownCompletionDocumentation = false;
  bool markdownSignatureDocumentation = false;
  bool completionSnippets = false;
  bool semanticTokenRefreshSupport = false;
  bool workspaceDocumentChanges = false;
  bool watchedFilesDynamicRegistration = false;
  std::unordered_set<std::string> watchedGenerationPaths;
  bool progressiveOpenDiagnostics = false;
  bool diagnosticRelatedInformation = false;
  bool diagnosticData = false;
  bool diagnosticUnnecessaryTag = false;
  bool diagnosticDeprecatedTag = false;
  bool codeActionLiterals = false;
  bool preferredCodeActions = false;
  bool hierarchicalDocumentSymbols = false;
  std::atomic<std::uint64_t> nextServerRequestId{1};
  llvm::thread completionWorker;
  std::vector<llvm::thread> analysisWorkers;
  llvm::thread reclamationWorker;
  llvm::thread bodyWorker;
  llvm::thread auditWorker;
  llvm::thread preambleWorker;
};

} // namespace

int main(int argc, char *argv[]) {
  // A macro worker is this executable started again, so this comes first.
  if (auto status = lang::driver::worker::configure(argc, argv))
    return *status;
  lang::installCrashHandlers(argc > 0 ? argv[0] : "gti_lsp");
  if (const auto wrong = lang::settleRegionCheckSetting()) {
    std::cerr << "gti_lsp: " << *wrong << '\n';
    return 64;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--version") {
    std::cout << "gti_lsp " << GTI_VERSION << '\n';
    return 0;
  }
  std::optional<lang::ExecutionProfile> executionProfile;
  std::optional<lang::RawPointerAuditMode> rawPointerAudit;
  std::optional<std::size_t> errorLimit;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    if (argument == "--error-limit" || argument.starts_with("--error-limit=")) {
      std::string_view value;
      if (argument == "--error-limit") {
        if (++index >= argc) {
          std::cerr << "gti_lsp: missing value after --error-limit\n";
          return 64;
        }
        value = argv[index];
      } else {
        value = argument.substr(std::string_view("--error-limit=").size());
      }
      std::string error;
      if (errorLimit) {
        std::cerr << "gti_lsp: --error-limit may be specified only once\n";
        return 64;
      }
      errorLimit = lang::parseCompileLimitValue(
          *lang::findCompileLimit("error-limit"), value, error);
      if (!errorLimit) {
        std::cerr << "gti_lsp: " << error << '\n';
        return 64;
      }
      continue;
    }
    if (argument == "--execution-profile") {
      if (++index >= argc) {
        std::cerr << "gti_lsp: missing name after --execution-profile\n";
        return 64;
      }
      if (executionProfile) {
        std::cerr
            << "gti_lsp: --execution-profile may be specified only once\n";
        return 64;
      }
      executionProfile = lang::parseExecutionProfile(argv[index]);
      if (!executionProfile) {
        std::cerr << "gti_lsp: --execution-profile must be single-threaded or "
                     "concurrent\n";
        return 64;
      }
      continue;
    }
    if (argument == "--raw-pointer-audit" ||
        argument.starts_with("--raw-pointer-audit=")) {
      std::string_view value;
      if (argument == "--raw-pointer-audit") {
        if (++index >= argc) {
          std::cerr
              << "gti_lsp: --raw-pointer-audit requires off, warn, or strict\n";
          return 64;
        }
        value = argv[index];
      } else {
        value =
            argument.substr(std::string_view("--raw-pointer-audit=").size());
      }
      if (rawPointerAudit ||
          !(rawPointerAudit = lang::parseRawPointerAuditMode(value))) {
        std::cerr << "gti_lsp: --raw-pointer-audit must be off, warn, or "
                     "strict and specified only once\n";
        return 64;
      }
      continue;
    }
    std::cerr << "gti_lsp: unknown option '" << argument << "'\n";
    return 64;
  }
  return LanguageServer(
             lang::discoverStandardLibrary(argc > 0 ? argv[0] : "gti_lsp",
                                           GTI_BUILD_STDLIB_ROOT),
             executionProfile, rawPointerAudit, errorLimit)
      .run();
}
