#pragma once

#include "gti/application_functions.h"
#include "gti/driver/compilation.h"
#include "gti/failure_metadata.h"
#include "gti/frontend.h"
#include "gti/llvm_backend.h"
#include "program_data.h"
#include "redone_functions.h"
#include "source_changes.h"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace lang::driver::detail {

// What a complete build leaves for later builds of the same executable: its
// objects, and what the callers of each function rely on. While only function
// bodies differ, a later build compiles the edited functions and links them
// over those objects.
class ApplicationRecords {
public:
  // Without a file, the build is the same but leaves nothing.
  ApplicationRecords() = default;
  // `producer` identifies everything that the objects depend on except the
  // application's source.
  ApplicationRecords(std::filesystem::path file, std::string producer,
                     bool testSuite,
                     std::span<const MacroHostInput> macroInputs)
      : file_(std::move(file)), producer_(std::move(producer)),
        testSuite_(testSuite), currentMacroInputs_(macroInputs) {}

  [[nodiscard]] bool canSave() const { return !file_.empty(); }
  void save(const FrontendResult &, const LlvmBaseDefinitions &,
            const std::vector<Diagnostic> &warnings,
            const std::vector<std::string> &objects,
            const std::vector<std::string> &testCases,
            const std::optional<std::string> &writtenEntry) const;

  // Whether a build of these inputs can extend the recorded one.
  [[nodiscard]] bool load(const CompilationInputs &);
  // The recorded functions that the build need not compile.
  [[nodiscard]] std::shared_ptr<const CheckedPackageEntries> entries() const;
  // What to compile. Nothing if the edits change what other functions rely on.
  [[nodiscard]] std::optional<LlvmReplacement>
  replacement(const FrontendResult &, bool closeCallers);
  // Compile bodies that the last build only checked, by the names that native
  // code generation listed.
  [[nodiscard]] bool compileFirst(const std::vector<std::string> &names);
  // Whether those functions have since been added to `entries`.
  [[nodiscard]] bool widened() { return std::exchange(widened_, false); }
  // The objects to link, given those that `replacement` made.
  [[nodiscard]] std::vector<std::string> link(std::vector<std::string> made,
                                              std::vector<std::string> symbols);
  // Leave the record of the edited program. Ask after `link`.
  [[nodiscard]] bool advance(const FrontendResult &, const LlvmReplacement &,
                             const std::vector<LlvmStorage> &,
                             const std::vector<Diagnostic> &warnings,
                             const std::vector<std::string> &testCases,
                             const std::optional<std::string> &writtenEntry);
  void write() const;
  // The record changed without a comparison.
  void dropCode() const;
  // With GTI_EDIT_COMPARE=1, aborts unless this is also the record of the whole
  // program. `edited` has the bodies that the edit compiled. Ask after
  // `advance`.
  void compare(const FrontendResult &whole, const FrontendResult &edited,
               const LlvmReplacement &,
               const std::vector<std::string> &testCases,
               const std::optional<std::string> &writtenEntry) const;
  // Then too, aborts if a body that the edit did not compile again has other
  // code than in the whole program of the last build.
  void compareCode(const FrontendResult &whole, const FrontendResult &edited,
                   const LlvmReplacement &) const;
  // Leaves this program's code for the comparison of the next edit.
  void writeCode(const FrontendResult &whole) const;

  // Every warning of the program, given those of what was checked again.
  [[nodiscard]] std::vector<Diagnostic>
  warnings(std::vector<Diagnostic> found) const;
  [[nodiscard]] static bool recordable(const std::vector<Diagnostic> &);

  // Whether the edited program has the recorded one's storage, which it links
  // to instead of defining. Ask after `replacement`. False with `widened` if an
  // edited function's own storage has other contents, which the next
  // `replacement` defines.
  [[nodiscard]] bool keepsStorage(const std::vector<LlvmStorage> &);
  void adoptStorage(const LlvmReplacement &);
  [[nodiscard]] const ProgramData &data() const { return data_; }
  [[nodiscard]] FunctionAt functionAt();
  [[nodiscard]] const PackageSourceChoice &packageSources() const {
    return packageSources_;
  }

  // Notes why the build compiles everything. False.
  bool miss(std::string_view reason);
  // Summarizes a rejected provisional analysis for the verbose build outcome.
  // Its diagnostics must not be published as diagnostics of the final build.
  bool missForDiagnostics(const FrontendResult &);
  // Whether the whole program has the errors that this part of it has, and no
  // others. Then `refuse` returns every diagnostic of the program.
  [[nodiscard]] bool settles(const FrontendResult &);
  [[nodiscard]] std::vector<Diagnostic> refuse(FrontendResult &&);
  [[nodiscard]] const std::string &outcome() const { return outcome_; }
  // Whether the build is the last one's code with an edit.
  [[nodiscard]] bool linked() const { return linked_; }
  // Explains every function that an accepted edit did again. Ask after
  // `replacement`, while the program it was given still exists.
  void explain(const FrontendResult &, int rounds);
  // Of a program with errors, which has nothing but its edited functions.
  void explainRefusal();
  [[nodiscard]] const RedoneFunctions &redone() const { return redone_; }
  [[nodiscard]] const std::vector<MacroHostInput> &macroInputs() const {
    return macroInputs_;
  }

private:
  // Describe what was built, or the part of it that an edit did again.
  [[nodiscard]] bool capture(const FrontendResult &,
                             const LlvmBaseDefinitions &,
                             const std::vector<std::string> &testCases,
                             const std::optional<std::string> &writtenEntry);

  // A source file and a position in it.
  using SourceName = std::pair<std::string, std::size_t>;
  // The kind of a body and its persistent identity.
  using BodyName = std::pair<unsigned, std::string>;
  using Cause = RedoneCause;
  enum class Recheck { Compare, Callers, Program };
  struct Body {
    std::size_t name = 0;
    CheckedPackageFunction checked;
    Recheck recheck = Recheck::Compare;
    // It is constexpr.
    bool constant = false;
  };
  struct FunctionUse {
    std::size_t position = 0;
    SourceName target;
  };
  struct Unit {
    std::string path;
    std::uint64_t digest = 0;
    // Exact producer input bytes, independently checked for link evidence.
    // Empty when the producer had no text, including an opaque dependency.
    std::string regionLinkSourceDigest;
    std::string embedded;
    std::string logicalName;
    // The bodies that read the number of a line, by where the line ends.
    std::set<std::pair<std::size_t, BodyName>> lineReaders;
    // Only for the application's own files. Braces record the producer's
    // resolved source-input macro selection for these exact bytes.
    std::string text;
    std::vector<std::size_t> proceduralSourceGroups;
    std::vector<Body> bodies;
    // What a caller takes from each body, where its signature says the rest.
    CheckedBodies checks;
    std::vector<DeclaredStatic> statics;
    // Its places in ConstantUses, and the functions that they run.
    std::set<std::pair<std::size_t, SourceName>> constants;
    // The same places, and the declarations whose lines they take.
    std::set<std::pair<std::size_t, SourceName>> lineConstants;
    // The names of the declarations here whose lines code reads, and the code.
    std::set<std::pair<std::size_t, BodyName>> declarationReaders;
    // Reverse query candidates. A resolved target narrows a candidate only
    // while declaration lookup and the consumer source remain unchanged.
    std::map<std::string, std::vector<FunctionUse>, std::less<>> functionUses;
    bool indexedUses = false;
    // Not the compiler's own.
    bool ordinary = false;
  };
  struct Function : ApplicationFunction {
    std::string symbol;
  };
  struct Defined {
    std::string symbol;
    bool raises = true;
    SourceName source;
    // The dispatcher uses an empty selector. Named test wrappers use theirs.
    std::optional<std::string> testSelector;
    // Of a constructor or destructor. A lambda has only its facts.
    ApplicationLifecycle lifecycle;
  };

  [[nodiscard]] bool matchStorage(const FrontendResult &,
                                  const PersistentInstanceIdentities &,
                                  LlvmReplacement &);
  // Whether an edited function declares it, so that the edit can define it.
  [[nodiscard]] bool definesStorage(const ProgramData::Datum &);
  [[nodiscard]] bool read();
  [[nodiscard]] const SourceText *read(const std::string &path);
  [[nodiscard]] std::optional<SourceChange> findEdits(const Unit &,
                                                      const std::string &text);
  [[nodiscard]] bool redoEdits(const std::string &path, const SourceChange &);
  [[nodiscard]] bool edit(const std::string &path, const SourceFunction &,
                          Cause = {});
  void restore(const Unit &, const Body &, std::size_t position);
  // Whether the declaration, or the function that it is written in, is one to
  // compile.
  [[nodiscard]] bool wasEdited(const std::string &path, std::size_t position);
  [[nodiscard]] bool expandPending(bool closeCallers = false);
  [[nodiscard]] bool affect(const SourceFunction &, const Cause &,
                            const std::string &path = {});
  [[nodiscard]] bool redeclare(const SourceFunction &);
  [[nodiscard]] bool reachesMacro(const std::string &path,
                                  const SourceFunction &);
  [[nodiscard]] bool redoConstant(const Unit &unit, std::size_t at,
                                  const Cause &cause);
  [[nodiscard]] bool redoLineReaders();
  [[nodiscard]] bool redoConstants(const std::string &path,
                                   const SourceFunction &);

  using UseIndex = ApplicationUseGraph::Index;
  // The application's own file, or null.
  [[nodiscard]] const Unit *ownUnit(const std::string &path) const;
  // Where a recorded declaration is now. Nothing if it is gone.
  [[nodiscard]] std::optional<SourceName> placeNow(const SourceName &) const;
  // The same for any place that the edits did not change.
  // A unit's checked bodies that no edit changed, where they are now.
  [[nodiscard]] CheckedBodies checksNow(const Unit &unit) const;
  [[nodiscard]] std::vector<DeclaredStatic> staticsNow(const Unit &unit) const;
  [[nodiscard]] BodyAsks asksNow(const BodyAsks &asks) const;
  [[nodiscard]] std::vector<BodyAsk>
  asksNow(const std::vector<BodyAsk> &asks) const;
  // Whether the last build's check of a body asked for another, by where they
  // are now.
  [[nodiscard]] bool asksFor(const SourceName &asker,
                             const SourceName &body) const;
  // Why a check that asked for `before` would now read other facts of them, if
  // `now` is what it asks for.
  [[nodiscard]] std::optional<std::string>
  reordered(const std::vector<BodyAsk> &before,
            const std::vector<BodyAsk> &now);
  // Redoes the bodies of which that holds. Nothing if it cannot.
  [[nodiscard]] std::optional<bool> redoReordered(const FrontendResult &built);
  // What the last build recorded of a body, by its place now.
  [[nodiscard]] const CheckedBody *checkBefore(const SourceName &now) const;
  [[nodiscard]] std::optional<SourceName> movedTo(const SourceName &) const;
  // How far a part of a changed file moved. Null if the edits changed it.
  [[nodiscard]] const MovedSource *
  movedPart(const std::string &path, std::size_t start, std::size_t end) const;
  // The lambdas of edited functions that need not be done again, and those that
  // they are the outermost of.
  [[nodiscard]] std::set<UseIndex> keepableLambdas() const;
  [[nodiscard]] bool isKeptLambda(const BodyName &) const;
  // The body, not itself a lambda, that a lambda's creators are in.
  [[nodiscard]] const ApplicationUseGraph::Row *
  outermost(const ApplicationUseGraph::Row &) const;
  // Whether a lambda has a type without a check of the function around it.
  [[nodiscard]] bool declarable(UseIndex) const;
  // The lambdas that the redone instances name and that no redone body makes.
  [[nodiscard]] std::set<UseIndex> declaredLambdas() const;
  // Those that read the number of a line, or hold one that does.
  [[nodiscard]] std::set<UseIndex> lineReadingLambdas() const;
  // Whether an edited program has the lambdas that it omits as the last build
  // did. Notes those that it does not.
  [[nodiscard]] bool matchLambdas(const FrontendResult &,
                                  const PersistentInstanceIdentities &,
                                  PackageInstanceKeys &);
  // Whether some code calls a function of this name without writing it.
  [[nodiscard]] bool isOpaque(const std::string &name) const;
  // The changed function that a lambda mentions, if any.
  [[nodiscard]] const Cause *mentions(const std::set<std::string> &names) const;
  // The row's lambda, with its requests in the table of `uses_`.
  [[nodiscard]] std::shared_ptr<const CheckedLambda>
  adopt(const InstanceRequestTable &, const CheckedLambda &);
  // The symbol for the code of a body that the last build did not compile.
  [[nodiscard]] static std::string addedSymbol(const BodyName &);
  // What `compare` compares, by what each row is about.
  [[nodiscard]] std::map<std::string, std::string> rows() const;
  void advanceUnits(const ApplicationRecords &part,
                    const std::set<BodyName> &done);
  void advanceUses(const ApplicationUseGraph &part,
                   const std::set<BodyName> &done);
  void dropUnreached();
  // Whether the program has the body without code for it.
  [[nodiscard]] bool leftUncompiled(const BodyName &) const;
  [[nodiscard]] static std::optional<ApplicationDemandGraph::Kind>
  demandKind(unsigned body);
  [[nodiscard]] static std::optional<unsigned>
      bodyKind(ApplicationDemandGraph::Kind);
  void advanceDemands(const std::optional<ApplicationDemandGraph> &part);
  [[nodiscard]] bool editable(const ApplicationUseGraph::Row &) const;
  [[nodiscard]] bool redone(const ApplicationUseGraph::Row &) const;
  // Compile a body again, or all that rely on one.
  [[nodiscard]] bool redo(UseIndex, const Cause &);
  [[nodiscard]] std::shared_ptr<const LambdaNames> lambdaNames() const;
  [[nodiscard]] bool initializesWith(const BodyName &) const;
  [[nodiscard]] bool redoInstance(UseIndex, const Cause &);
  [[nodiscard]] bool redoCreators(UseIndex);
  [[nodiscard]] bool redoInstances(const SourceName &, const Cause &);
  [[nodiscard]] bool redoUsers(UseIndex, const Cause &);
  [[nodiscard]] bool redoUsers(const BodyName &, const Cause &);
  // The bodies with code that is left out because it never runs, themselves or
  // in what they use.
  [[nodiscard]] std::set<UseIndex> leavingOut() const;
  // Those that rely on what implements a view.
  [[nodiscard]] bool redoViewUsers(const ApplicationInventory::Changes &,
                                   const Cause &);
  // Those that call a function through a pointer, themselves or in what they
  // call.
  [[nodiscard]] bool redoPointerCalls(const Cause &);
  // A cause for the users of a fact that differs from the record.
  [[nodiscard]] Cause factChanged(std::string fact, std::string reason);
  // Finds the views whose implementations differ from the record, for the
  // causes that say so.
  void confirmViews(
      const std::vector<std::pair<const std::optional<ApplicationInventory> *,
                                  const ApplicationInventory *>> &);
  // Takes back the reasons that were only true in an earlier round.
  void confirmCauses();
  // The storage that a body uses, as ApplicationStorageNames writes it.
  [[nodiscard]] std::set<std::string> storageOf(const BodyName &) const;
  // The functions and lambdas whose address the last build takes, or without
  // `all`, those of them that the edits leave.
  [[nodiscard]] std::set<BodyName> pointerTargets(bool all = false) const;

  std::filesystem::path file_;
  std::string producer_;
  bool testSuite_ = false;
  std::span<const MacroHostInput> currentMacroInputs_;
  std::vector<MacroHostInput> macroInputs_;
  std::vector<std::string> testCases_;
  std::vector<Unit> units_;
  std::map<std::string, Function> functions_;
  std::map<BodyName, Defined> bodies_;
  ProgramData data_;
  // The edited program's, and the rows of both that are one datum.
  ProgramData currentData_;
  std::vector<std::pair<std::size_t, std::size_t>> storageMatches_;
  // Storage of edited functions to define, by identity, and the recorded rows
  // that the edited program does not have.
  std::set<std::string> redefined_;
  std::set<std::size_t> removedStorage_;
  PersistentInstanceIdentities currentIds_;
  // Polymorphic classes, and whether the program allocates objects of each.
  std::map<std::string, bool> polymorphic_;
  std::optional<ApplicationInventory> inventory_;
  // Full-producer link facts. An edited or failed load cannot expose them.
  std::optional<RegionLinkInventory> regionLinkInventory_;
  PackageRelations regionLinkRows_;
  bool regionLinkInputsCurrent_ = false;
  // Complete diagnostic-scope inventory; distinct from executable reachability.
  std::optional<ApplicationInventory> diagnosticInventory_;
  bool diagnosticSuffixPresent_ = false;
  // Stable trace from the complete producer; read alone grants no reuse.
  std::optional<ApplicationDemandGraph> demandGraph_;
  bool demandGraphTooLarge_ = false;
  // What an accepted edit found of it.
  std::optional<ApplicationInventory> newInventory_;
  // The symbols of the code that initializes the program and that starts it.
  std::string initializerSymbol_, startupSymbol_;
  bool startsThreads_ = false;
  // What the last whole build took from the sources of packages, of what the
  // program still has.
  PackageSourceChoice packageSources_;
  bool runsTasks_ = false;
  LlvmBaseDefinitions base_;
  // The complete build's failures, and whether edits have moved them since.
  FailureTable failures_;
  bool failuresMoved_ = false;
  // The failures of each edit that still has code in the program, by the name
  // that its code has for them.
  std::map<std::string, FailureTable> layers_;
  std::size_t nextLayer_ = 0;
  // What the complete build compiled, and the code of each body that an edit
  // has compiled since, by symbol.
  std::vector<std::string> objects_;
  struct Overlay {
    std::string layer;
    std::string object;
  };
  std::map<std::string, Overlay> overlays_;
  // This edit's own, and the symbol that each defines.
  std::vector<std::string> newObjects_, newSymbols_;
  const SourceManager *sources_ = nullptr;
  std::map<std::string, std::vector<std::size_t>> currentSourceGroups_;
  std::map<std::string, std::optional<SourceText>> read_;
  std::set<std::string> changedUnits_;
  // Callees with checked uses the source index cannot locate, other than those
  // that a row of `uses_` says.
  std::set<std::string> opaqueCallees_;
  // See CheckedPackageEntries.
  BodyAsks asks_;
  // The functions to compile, and the names whose users are among them.
  std::set<SourceName> edited_;
  // Those that the last build did not have.
  std::set<SourceName> added_;
  // The other bodies to compile, which no place in the source names alone.
  std::map<BodyName, Cause> stale_;
  // The lambdas that rely on something that changed, with it.
  std::map<BodyName, Cause> staleLambdas_;
  // The lambdas that could not be declared from their records.
  std::set<BodyName> undeclarable_;
  // Those that read the number of a line that the edit moved.
  std::set<BodyName> movedReaders_;
  ApplicationUseGraph uses_;
  std::vector<std::vector<UseIndex>> users_;
  std::map<BodyName, UseIndex> useRows_;
  std::map<SourceName, Cause> causes_;
  // The facts that differ from the record in the last round, and what the
  // record said of the implementations before the first.
  std::set<std::string> changedFacts_;
  std::optional<ApplicationInventory> firstInventory_;
  std::optional<ApplicationInventory> firstDiagnosticInventory_;
  std::map<SourceName, Recheck> unrecorded_;
  std::vector<SourceName> pending_;
  // The constructors whose users must be too.
  std::vector<std::pair<SourceName, Cause>> pendingUsers_;
  std::set<std::string> affected_;
  // The names of the functions that changed for their users.
  std::map<std::string, Cause> affectedNames_;
  std::set<SourceName> propagated_;
  bool redeclared_ = false;
  // Functions that are gone, by their old positions.
  std::set<SourceName> removed_;
  bool widened_ = false;
  // Where each recorded function is now.
  std::map<SourceName, CheckedPackageFunction> checked_;
  // Those that are constexpr.
  std::set<SourceName> constants_;
  std::map<std::string, std::map<std::size_t, std::size_t>> kept_;
  // Where the rest of each changed file is now.
  std::map<std::string, std::vector<MovedSource>> remains_;
  // Functions in which only space and comments changed, by recorded place.
  std::set<SourceName> respaced_;
  std::vector<MovedSource> moved_;
  // The lambdas of edited functions that this edit left alone, and where the
  // text of each is now, by file.
  std::set<BodyName> keptLambdas_;
  std::map<std::string, std::vector<MovedSource>> keptText_;
  std::vector<Diagnostic> warnings_;
  std::string outcome_;
  bool linked_ = false;
  RedoneFunctions redone_;
};

} // namespace lang::driver::detail
