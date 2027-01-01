#pragma once

#include "gti/token.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lang {

enum class DiagnosticSeverity {
  Error = 1,
  Warning = 2,
  Information = 3,
  Hint = 4,
};

enum class DiagnosticPhase {
  Lexing,
  SourceLoading,
  Parsing,
  Semantics,
  Driver,
  Backend,
};

enum class DiagnosticTag {
  Unnecessary = 1,
  Deprecated = 2,
};

struct SourceSpan {
  std::string source;
  std::size_t start = 0;
  std::size_t end = 0;
  int line = 1;

  friend bool operator==(const SourceSpan &, const SourceSpan &) = default;
};

struct RelatedDiagnostic {
  SourceSpan span;
  std::string message;

  friend bool operator==(const RelatedDiagnostic &,
                         const RelatedDiagnostic &) = default;
};

enum class RepairApplicability {
  MachineApplicable,
  RequiresReview,
  Incomplete,
};

struct FixIt {
  SourceSpan span;
  std::string replacement;
  std::string message;
  bool preferred = true;
  // Preference is presentation, not proof that a repair preserves intent.
  RepairApplicability applicability = RepairApplicability::RequiresReview;
  // Within one diagnostic, equal nonempty IDs form an atomic edit group.
  // Different IDs are alternatives; an empty ID is a legacy singleton.
  std::string repairId;

  friend bool operator==(const FixIt &, const FixIt &) = default;
};

// Producer evidence for diagnostic-only region comparison. This does not
// authorize ordinary acceptance or stand in for HIR/MIR verification.
enum class DiagnosticContinuation { RequiresStructure, BorrowConstraintOnly };

struct Diagnostic {
  std::string code;
  DiagnosticPhase phase = DiagnosticPhase::Semantics;
  DiagnosticSeverity severity = DiagnosticSeverity::Error;
  std::string group;
  SourceSpan primary;
  std::string message;
  std::vector<RelatedDiagnostic> related;
  std::vector<FixIt> fixes;
  std::vector<std::string> hints;
  std::vector<DiagnosticTag> tags;
  // Compiler-owned unresolved declaration query. Discovery may use this leaf
  // name to find candidates, but only ordinary frontend reanalysis can prove
  // an include fixes the lookup in its actual scope. Never parse message text.
  std::string missingIncludeName;
  // The qualifier resolved to an enum whose declaration lacks this member.
  bool missingEnumerator = false;
  // Overload resolution failed at this construction expression.
  bool constructorOverloadFailure = false;
  // The unresolved use and its suggested binding were checked in the same
  // lexical environment. This distinguishes a local edit from import advice.
  bool localNameRepair = false;
  // A native macro refusal that an error in the same list already explains.
  // It is a warning only while the analysis runs, so that it moves and leaves
  // with the list; settleOmittedRefusals then drops it or makes it the error.
  bool omittedRefusal = false;
  // Default closed, including diagnostics reconstructed without this evidence.
  DiagnosticContinuation continuation =
      DiagnosticContinuation::RequiresStructure;

  friend bool operator==(const Diagnostic &, const Diagnostic &) = default;
};

// A caller's filter cannot override structural refusals. In particular, a
// fallback for an unexpanded macro must survive even a catch-all callback.
[[nodiscard]] inline bool
permitsBorrowComparisonContinuation(const Diagnostic &diagnostic) {
  return diagnostic.severity == DiagnosticSeverity::Error &&
         diagnostic.phase == DiagnosticPhase::Semantics &&
         diagnostic.continuation ==
             DiagnosticContinuation::BorrowConstraintOnly;
}

[[nodiscard]] inline bool
hasErrorDiagnostics(std::span<const Diagnostic> diagnostics) {
  for (const Diagnostic &diagnostic : diagnostics) {
    if (diagnostic.severity == DiagnosticSeverity::Error)
      return true;
  }
  return false;
}

// Cooperative frontend work budget. Inspect committed diagnostics only: a
// speculative query may discard its errors and must not consume this budget.
[[nodiscard]] std::size_t
errorDiagnosticCount(std::span<const Diagnostic> diagnostics);
[[nodiscard]] bool errorLimitReached(std::span<const Diagnostic> diagnostics,
                                     std::size_t limit);
// Retains at most limit errors and emits one terminal diagnostic. Returns
// true when analysis must stop. Zero means unlimited.
bool applyErrorLimit(std::vector<Diagnostic> &diagnostics, std::size_t limit);

// Immutable diagnostic presentation policy resolved by a driver adapter.
// Warning groups are compiler-owned stable names such as `unused-mut`; only
// diagnostics whose registered severity is Warning can be suppressed.
class WarningPolicy final {
public:
  WarningPolicy() = default;
  explicit WarningPolicy(std::vector<std::string> disabledGroups);

  [[nodiscard]] const std::vector<std::string> &disabledGroups() const;
  [[nodiscard]] bool suppresses(const Diagnostic &diagnostic) const;

private:
  std::vector<std::string> disabledWarningGroups;
};

// Warning names accepted by command-line and manifest adapters come from the
// typed diagnostic registry rather than a second hand-maintained list.
[[nodiscard]] bool isKnownWarningGroup(std::string_view group);

SourceSpan tokenSpan(const Token &token);
Diagnostic makeDiagnostic(std::string code, DiagnosticPhase phase,
                          SourceSpan primary, std::string message);
Diagnostic makeDiagnostic(std::string code, DiagnosticPhase phase,
                          const Token &token, std::string message);

struct SourceLocation {
  std::size_t line = 1;
  std::size_t column = 1;
  std::size_t lineStart = 0;
  std::size_t lineEnd = 0;
};

class SourceManager {
public:
  void clear();
  void set(std::string name, std::string source);
  [[nodiscard]] const std::string *find(std::string_view name) const;
  [[nodiscard]] std::vector<std::string> names() const;
  [[nodiscard]] SourceLocation locate(const SourceSpan &span) const;
  [[nodiscard]] std::string_view line(const SourceSpan &span) const;

private:
  // Text plus the byte offset of every line start. The index makes locate()
  // a binary search instead of a scan from the first byte, and it is built
  // once when the source is registered.
  struct Entry {
    std::string text;
    std::vector<std::size_t> lineStarts;
  };

  struct TransparentStringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view value) const {
      return std::hash<std::string_view>{}(value);
    }
  };

  [[nodiscard]] const Entry *findEntry(std::string_view name) const;

  std::unordered_map<std::string, Entry, TransparentStringHash, std::equal_to<>>
      sources;
};

inline constexpr std::string_view phaseName(DiagnosticPhase phase) {
  switch (phase) {
  case DiagnosticPhase::Lexing:
    return "lexing";
  case DiagnosticPhase::SourceLoading:
    return "source";
  case DiagnosticPhase::Parsing:
    return "parsing";
  case DiagnosticPhase::Semantics:
    return "semantics";
  case DiagnosticPhase::Driver:
    return "driver";
  case DiagnosticPhase::Backend:
    return "backend";
  }
  return "compiler";
}

} // namespace lang
