#pragma once

// The RFC 0021 borrow check. Shadow reporting is diagnostic-only; explicit
// qualification and native admission require complete frontend-owned proofs.

#include "gti/borrow_check_options.h"
#include "gti/diagnostic.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/region_relations.h"
#include "gti/region_scheme.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

enum class RegionVerdict : std::uint8_t { Accepted, Rejected, Unsupported };

struct RegionCheckStep {
  std::string what;
  MirInstructionId instruction = 0;
  std::optional<SourceSpan> source;
};

struct RegionCheckError {
  // A stable name for tools; see formatRegionReport.
  std::string_view kind;
  std::string message;
  MirInstructionId instruction = 0;
  // Where the error shows: the conflicting use, or the borrow when a scope
  // ends without source of its own, or the declaration.
  std::optional<SourceSpan> source;
  // Where the borrow was made. For a missing relation, where it comes in, or
  // the method that is overridden.
  std::optional<SourceSpan> borrow;
  // The steps that carry the borrow to where it is needed.
  std::vector<RegionCheckStep> path;

  // What the operation does with the borrowed storage, for its message.
  enum class Access : std::uint8_t {
    None,
    Read,
    Write,
    Move,
    SharedBorrow,
    MutableBorrow,
    MutableCall,
    // A mutable call on an object that can be moved but not copied.
    MoveOnlyReceiver,
    // A function called here reaches the global that is borrowed.
    Callee,
    Suspension,
    End,
  };
  Access access = Access::None;
  bool exclusiveBorrow = false;
  // The variable that is borrowed, if it is one and not a part of it.
  std::string borrowed;
  bool temporary = false;
  // The variable of this body that holds what is borrowed, whole or in part.
  std::string owner;
  std::optional<SourceSpan> ownerPlace;
  // It ends with the function, not with a block or a turn of a loop before.
  bool ownerEndsWithFunction = false;
  // Where the borrow is needed next, and whether that is in a later iteration
  // of a loop or in the destructor of the variable `holder`.
  std::optional<SourceSpan> laterUse;
  bool laterIteration = false;
  // The use is a result that waits to be returned while destructors run.
  bool laterReturn = false;
  std::string holder;
  // For a relation that the signature leaves out: the parameter, or `this`,
  // that lends and the one that keeps, each empty for the result.
  std::string lender;
  std::string keeper;
  bool overriding = false;
  // The body is an override, so only the base method can add the relation.
  bool inOverride = false;
  // Where the body puts the borrow in something that outlives it.
  std::optional<SourceSpan> store;
  // What asks for the longer life there: the place that keeps the borrow, a
  // lifetime that the source names, or a call that keeps it for good.
  enum class Demand : std::uint8_t { Kept, Written, StaticCall };
  Demand demand = Demand::Kept;
  // The variable whose destructor runs while the borrow is still needed, and
  // can write to what is borrowed through a reference that it holds.
  std::string destroyer;
  std::optional<SourceSpan> destroyerPlace;
  // The body hands the borrow to its caller with `return`.
  bool returned = false;
  // The body keeps the borrow past what a mutable global or a `thread_local`
  // variable can lend for.
  enum class Persistent { No, Global, ThreadLocal };
  Persistent persistent = Persistent::No;
  // The mutable global that is borrowed, by its identity.
  std::string global;
  // Set if the conflict is only there because C functions can run a callback
  // that C was given earlier: those calls, each with the callback if the
  // program shows which one reaches the global.
  struct CallsBack {
    std::string function;
    std::optional<SourceSpan> place;
    std::string callback;
    // The global's name, if the source has one.
    std::string global;
  };
  std::vector<CallsBack> callsBack;
};

inline constexpr std::size_t staticSlotPosition =
    std::numeric_limits<std::size_t>::max();

// Lifetimes to write in the source. Every edit names one lifetime.
struct LifetimeSuggestion {
  struct Edit {
    enum class Place {
      // `<name>` behind the token, or `name` instead of it.
      Behind,
      Instead,
      // The type or declaration that the token names gets `name` as the
      // lifetime with the number `index` in its angle brackets.
      Argument,
      Parameter,
    };
    Place place = Place::Behind;
    SourceSpan token;
    std::string name;
    std::size_t index = 0;
    // How many of them the type has already.
    std::size_t written = 0;
    // The type has another lifetime that stays without a name.
    bool partial = false;
  };
  struct Declaration {
    // Something inside the declaration, on its first line.
    SourceSpan start;
    SourceSpan name;
    std::vector<Edit> edits;
  };
  // The one with the error first.
  std::vector<Declaration> declarations;
  // Where the error is in a caller: the functions whose results are not
  // written as their bodies make them.
  std::vector<std::string> callees;
  // Set instead: why nothing is suggested.
  std::string none;
  // The check accepts the body with these lifetimes written, and still accepts
  // every body that they change or that calls it. Not determined for a
  // suggestion that has `callees`.
  bool accepted = false;
};

// The same as text.
struct WrittenSuggestion {
  // A declaration up to its body, with the edits made.
  struct Head {
    std::string source;
    int line = 0;
    std::string text;
  };
  struct Edit {
    std::string source;
    std::size_t start = 0;
    std::size_t end = 0;
    std::string replacement;
  };
  // The body still writes a lifetime that its result had before.
  struct Use {
    std::string source;
    int line = 0;
    std::string name;
  };
  std::vector<Head> heads;
  std::vector<Edit> edits;
  std::vector<Use> uses;
};

[[nodiscard]] std::optional<WrittenSuggestion>
writeSuggestion(const LifetimeSuggestion &suggestion,
                const SourceManager &sources);

// Why a callable is refused that is for one lifetime, such as `static`, where
// each call chooses one. As the only reason in `RegionBodyReport::unsupported`
// it is the program's mistake and no gap of the checker, so the finished report
// has an error of this kind instead, at the object that the callable is for.
inline constexpr std::string_view callableForOneLifetime =
    "a callable for one lifetime where each call chooses";
inline constexpr std::string_view callableForOneLifetimeKind =
    "callable-for-one-lifetime";

struct RegionBodyReport {
  MirBodyAddress address;
  std::string name;
  RegionVerdict verdict = RegionVerdict::Accepted;
  std::vector<RegionCheckError> errors;
  // A constant may have no MIR address. Keep its declaration for the
  // diagnostic without pretending that it has an executable proof.
  std::optional<SourceSpan> missingConstant;
  // What to write if the errors are about a relation that is not written.
  std::optional<LifetimeSuggestion> suggestion;
  // Why the body could not be checked, with how often.
  std::map<std::string, std::size_t> unsupported;
  // Where each of them first is, if the source shows it.
  std::map<std::string, SourceSpan> unsupportedAt;
  // For a borrow of a mutable global that cannot be judged: the nearest body
  // that the calls lead to and whose effects on globals are not known.
  struct UnknownEffects {
    MirBodyAddress address;
    std::string name;
  };
  std::optional<UnknownEffects> unknownEffects;
  // Where `callableForOneLifetime` is a reason.
  std::optional<SourceSpan> oneLifetimeCallable;
  // Conflicts with code that only the program that uses this library knows.
  std::size_t leftToProgram = 0;
  // Set when the independent verifier refuses the solver's answer.
  std::optional<std::string> verification;
  // Relations callers must satisfy (LC-7), between positions in the
  // signature's list of slots.
  // The second is `staticSlotPosition` when a type argument must be static.
  std::vector<std::pair<std::size_t, std::size_t>> inferred;
  // What a later build can know of a body that it does not lower again. Not
  // determined unless the body was accepted.
  RegionRelations row;
  // Digest of all that the solver was given, with program-wide numbers replaced
  // by their order of appearance. Only if asked for.
  std::string constraints;

  std::size_t instructions = 0;
  std::size_t points = 0;
  std::size_t regions = 0;
  std::size_t flows = 0;
  std::size_t loans = 0;
  std::size_t accesses = 0;
  std::uint64_t nodeVisits = 0;
  // How often the fixed point over recursive functions checked the body.
  std::size_t rounds = 0;
  double generateMicroseconds = 0;
  double solveMicroseconds = 0;
  double verifyMicroseconds = 0;
};

// LC-4 observation only. An empty set is a real lookup with no matching
// implementation in this snapshot. It says nothing about another link.
struct RegionClassQueries {
  using Instances = std::map<HirClassInstanceId, std::set<HirClassInstanceId>>;
  Instances local;
  bool incomplete = false;
  std::map<std::string, std::set<std::string>> named;
};

struct RegionCheckReport {
  std::vector<RegionBodyReport> bodies;
  // Bodies that need no verdict, because they have no code.
  std::vector<MirBodyAddress> settled;
  // All others that are not in `bodies`.
  std::vector<MirBodyAddress> unjudged;
  // What another analysis of the same sources finds each body by. Taken during
  // the check: what its frontend returns no longer has what nothing calls.
  struct Name {
    std::string instance;
    std::string declaration; // Empty for what only the compiler wrote.
    std::optional<SourceSpan> place;
    bool evaluated = false;
    bool omitted = false;
    // Enumeration includes declarations without a local body. Keep them
    // available for the audit without attributing a judgment to them.
    enum class Coverage { Judged, Empty, Startup, External, Omitted, Unjudged };
    Coverage coverage = Coverage::Unjudged;
    // Opt-in coverage evidence about actual function and enclosing-class type
    // arguments. This is independent of whether the body has a judgment.
    struct GenericArguments {
      std::size_t count = 0;
      std::size_t withLifetimes = 0;
      bool complete = true;
    };
    std::optional<GenericArguments> genericArguments;
  };
  std::map<std::pair<MirBodyKind, std::size_t>, Name> names;
  // The bodies the program has, counted from its tables and not by the check:
  // every one is in `bodies` or in `skipped`, which says why it was not
  // judged. A declaration without code here is no body.
  std::size_t programBodies = 0;
  std::map<std::string, std::size_t> skipped;
  // Bodies in the program's own generic code that nothing instantiates, as
  // "NAME (FILE:LINE)". They have no MIR, and rustc would judge them.
  std::vector<std::string> uninstantiated;
  // False when the program was rejected before it had MIR.
  bool hasMir = false;
  // With `RegionProgram::Part`: how often a body was judged without code that
  // the rest of the program can have. The judgment is final if this is zero.
  std::size_t openQuestions = 0;
  // All of the check, its shared tables included.
  double microseconds = 0;
  std::map<std::pair<MirBodyKind, std::size_t>, RegionClassQueries>
      classQueries;
};

// Diagnostic evidence from one actual checked graph, never execution authority.
struct RegionCheckObservation {
  std::shared_ptr<const RegionCheckReport> report;
  std::string mir;
};

// What is judged. A program is judged with all bodies of its libraries, and
// knows the code that a callback, a virtual call or a destructor runs.
enum class RegionProgram {
  Whole,
  // A library that GTI programs use. A conflict with nothing but code that the
  // program chooses is left to it, and counted in `leftToProgram`.
  Library,
  // Some files of the program are not lowered, as in an editor. The same, and
  // `openQuestions` also counts what else those files could change.
  Part
};

[[nodiscard]] RegionCheckReport
checkRegions(const HirProgram &hir, const MirProgram &mir,
             RegionSchemeProvider &schemes, bool digests = false,
             RegionProgram judged = RegionProgram::Whole);

// A declaration location shared by the diagnostic and comparison paths.
[[nodiscard]] std::optional<SourceSpan>
regionDeclaration(const HirProgram &hir, MirBodyAddress address);

// Converts a judgment of this exact HIR/MIR snapshot to structured compiler
// diagnostics. Missing or ambiguous coverage cannot count as success. Proof
// annotations are for the side-by-side test harness only.
//
// A request that may lack definitions, as an editor's, passes `fragment`. A
// body that is unproven only because it calls a function that is declared and
// not defined then gives no error; a build reports the missing definition.
//
// With `graph`, an error about a missing relation shows the declarations to
// write, if the check accepts them and all are in the package of the entry.
[[nodiscard]] std::vector<Diagnostic>
regionCheckDiagnostics(const RegionCheckReport &report, const HirProgram &hir,
                       const MirProgram &mir, const SourceManager &sources,
                       std::string_view compilation, bool proofHints = false,
                       bool fragment = false,
                       const SourceGraph *graph = nullptr);

// One line for each body whose solution the verifier refuses: a mistake in the
// check itself, never in the program. Empty when there is none. A report ends
// with them, and tools treat such a line as a failure.
[[nodiscard]] std::string regionInternalErrors(const RegionCheckReport &report);

// One line that shows the check ran, whatever it found. Tools read it, so its
// fields keep their names and order.
[[nodiscard]] std::string formatRegionSummary(const RegionCheckReport &report);

// The summary, then what was found. More kinds of line are read by tools:
//
//   region-check total: program=N bodies=N accepted=N rejected=N ...
//       skipped-empty=N skipped-startup=N skipped-omitted=N unaccounted=N
//       incomplete=N
//   region-check reject: kind=KIND function=NAME line=N column=N
//       borrow-line=N borrow-column=N file=PATH
//
// each on one line. If generic code of the program has no instance, also
//
//   region-check uninstantiated: N generic bodies without a verdict
//   region-check uninstantiated: NAME (FILE:LINE)
//
// with the names if `everyBody` is set. `unaccounted`
// is 0 unless a body was neither judged nor skipped for a named reason.
// `incomplete` counts the unsupported bodies that lowering stopped in, most of
// them after an error of today's checker. A line or column that is not known is
// 0. KIND is moved-while-borrowed, destroyed-while-borrowed,
// written-while-borrowed, borrowed-while-mutably-borrowed,
// mutably-borrowed-while-borrowed, lifetime-too-short, not-static,
// callable-for-one-lifetime or relation-missing.
//
// `foreign` has the files that the program's author cannot change, so nothing
// is written into them.
[[nodiscard]] std::string
formatRegionReport(const RegionCheckReport &report, bool everyBody,
                   const SourceManager *sources = nullptr,
                   const std::set<std::string> &foreign = {},
                   std::string_view compilation = {});

// Machine-readable identity shared by shadow reports and native diagnostics.
// The compilation is the entry source path; its UTF-8 bytes are hex encoded.
// An absent qualifier is printed as "-" and cannot qualify a default switch.
[[nodiscard]] std::string regionProofFile(std::string_view name);

[[nodiscard]] std::string
formatRegionProofIdentity(MirBodyAddress address, std::string_view compilation);

// The report of one analysis, or the line "region-check NOT JUDGED: <reason>"
// in place of all of it: without `report` the analysis never reached the
// check, and after an internal error its verdicts count for nothing. The reason
// starts with "refused today: " or "internal error: " when an error is the
// reason. `besideErrors` adds what the check says about the MIR that an
// internal error left, each line starting with "beside-error" in place of
// "region-check", or "beside-error NO MIR".
[[nodiscard]] std::string formatRegionCheck(const FrontendResult &result,
                                            const RegionCheckReport *report,
                                            bool everyBody,
                                            bool besideErrors = false);

// The report of an analysis that overlooked errors, one of `overlooked` for
// each. It is not a verdict on the program: the first line is a NOT JUDGED
// line, and every other starts with "past-refusal" in place of "region-check".
[[nodiscard]] std::string
formatPastRefusal(const std::vector<Diagnostic> &overlooked,
                  const std::string &report);

// Fills in the bodies without a verdict, `settled` and `unjudged`, and the
// names of all.
void settleRegionBodies(const HirProgram &hir, const MirProgram &mir,
                        RegionSchemeProvider &schemes,
                        RegionCheckReport &report,
                        bool collectGenericArguments = false);

// The bodies of one analysed program that `report` accounts for, named so that
// another analysis of the same sources finds them again: judged, or without
// code. Empty when the program was not judged.
[[nodiscard]] std::set<std::string>
accountedRegionBodies(const RegionCheckReport *report);

// Compares them with the program that code generation gets, and prints
//
//   region-check linked: bodies=N by-declaration=N unaccounted=N
//
// with a line "region-check NOT JUDGED: NAME" for each unaccounted body.
// `by-declaration` counts written bodies without a name of their own, as two
// closures in one macro. They are accounted for when the check judged all that
// share the declaration and there are no more of them here.
[[nodiscard]] std::string
formatLinkedBodies(const FrontendResult &built,
                   const std::set<std::string> &accounted);

// Only a successful build's own analysis can publish reusable rows, with
// `Store`. A diagnostic or second analysis can still report the exact same
// evidence.
//
// Enters the rows of `report` in the program of `result`, which may number its
// instances differently, and lists them, one line for each body that has a name
// of its own:
//
//   region-check record: VERDICT WHAT row=ROW constraints=DIGEST
//       errors=DIGEST name=NAME
//
// on one line; `errors` covers all that the check says against the body.
// The lines of a `part` of a program start with "region-check part record", and
//
//   region-check reused: WHAT row=ROW name=NAME
//
// lists the bodies it lacks, with the row that came with each.
[[nodiscard]] std::string recordRegionRows(FrontendResult &result,
                                           const RegionCheckReport &report,
                                           bool part, RegionRecordMode mode,
                                           bool trace = true);

// Reads GTI_REGION_CHECK and GTI_NATIVE_BORROW_CHECK once, when a program
// starts and before it has threads. For GTI_REGION_CHECK an empty value, `0`
// and `off` mean no check and remove the variable, so that from then on it is
// set exactly when the check is on, here and in the processes this one starts.
// Returns what is wrong with any other value that `printRegionCheck` doesn't
// know, and with a value of GTI_NATIVE_BORROW_CHECK other than `0` and `1`.
[[nodiscard]] std::optional<std::string> settleRegionCheckSetting();

// Whether `error` is of a lifetime rule of the semantic analysis that this
// check decides instead.
[[nodiscard]] bool replacedByRegionCheck(const Diagnostic &error);

// Part of the keys of a build that this check judges. Raise it with
// every change of a verdict or of a row.
inline constexpr std::string_view regionRulesVersion =
    "57-written-result-lifetimes";

// With a report asked for, says that a build stopped before this target.
void printUnreachedTarget(const BorrowCheckOptions &options,
                          std::string_view target);

// With a report asked for, says that this command does not compile a package's
// build script. `gti build` judges the script's program.
void printUncompiledBuildScript(const BorrowCheckOptions &options,
                                const std::filesystem::path &script);

// For compiler developers: with GTI_REGION_CHECK=1 in the environment, runs
// `analyze` once more with its own options, checks that program and prints the
// report to standard error. The value is a list of words with commas. `all`
// lists accepted bodies too, and `beside-errors` also shows what
// formatRegionCheck adds for them. `past-refusals` overlooks the lifetime
// errors that this check replaces, GTI-S2017, GTI-S2045 and GTI-S2127, and
// prints what formatPastRefusal says when there was one.
// Nothing is shared with the caller's analysis, so its result cannot change.
// Returns the bodies it accounts for. Without the variable this does nothing.
std::optional<std::set<std::string>> printRegionCheck(
    FrontendOptions options,
    const std::function<FrontendResult(const FrontendOptions &)> &analyze);

// The same check in the analysis of the build itself, whose result it leaves
// as it is. `attach` says whether it applies: the variable is set, and neither
// `past-refusals` nor `second` is among its words. `second` asks for the
// analysis of its own that printRegionCheck makes, to compare the two. `print`
// takes the result of the last analysis with these options.
class BuildRegionCheck {
public:
  BuildRegionCheck();
  ~BuildRegionCheck();
  BuildRegionCheck(const BuildRegionCheck &) = delete;
  BuildRegionCheck &operator=(const BuildRegionCheck &) = delete;

  [[nodiscard]] bool attach(FrontendOptions &options);
  std::set<std::string> print(const FrontendResult &result);
  // For the word `records`: gives the program of the last analysis its rows
  // and prints them. A `part` of a program lacks the bodies that packages or
  // an earlier build supply; it is not reported otherwise.
  void record(FrontendResult &result, bool part);

private:
  struct State;
  friend std::optional<std::set<std::string>> printRegionCheck(
      FrontendOptions options,
      const std::function<FrontendResult(const FrontendOptions &)> &analyze);
  std::unique_ptr<State> state;
};

// The text of the last program `printRegionCheck` checked, printed by
// `MirPrinter` without the check. `--emit-mir` writes it when today's checker
// rejects the program. Empty without the variable, without MIR, and unless
// `keepCheckedMir` was called before: the text of a large program needs
// gigabytes.
void keepCheckedMir();
[[nodiscard]] std::string checkedMirText();

} // namespace lang
