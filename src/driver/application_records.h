#pragma once

#include "gti/application_functions.h"
#include "gti/driver/compilation.h"
#include "gti/failure_metadata.h"
#include "gti/frontend.h"
#include "gti/llvm_backend.h"
#include "program_data.h"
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
  // Whether those functions have since been added to `entries`.
  [[nodiscard]] bool widened() { return std::exchange(widened_, false); }
  // The objects to link, with the new one last.
  [[nodiscard]] std::vector<std::string> link(std::string object);

  // Every warning of the program, given those of what was checked again.
  [[nodiscard]] std::vector<Diagnostic>
  warnings(std::vector<Diagnostic> found) const;
  [[nodiscard]] static bool recordable(const std::vector<Diagnostic> &);

  // Whether the edited program has the recorded one's storage, which it links
  // to instead of defining. Ask after `replacement`.
  [[nodiscard]] bool keepsStorage(const std::vector<LlvmStorage> &);
  [[nodiscard]] const ProgramData &data() const { return data_; }
  [[nodiscard]] FunctionAt functionAt();

  // Notes why the build compiles everything. False.
  bool miss(std::string_view reason);
  // Summarizes a rejected provisional analysis for the verbose build outcome.
  // Its diagnostics must not be published as diagnostics of the final build.
  bool missForDiagnostics(const FrontendResult &);
  [[nodiscard]] const std::string &outcome() const { return outcome_; }
  [[nodiscard]] const std::vector<MacroHostInput> &macroInputs() const {
    return macroInputs_;
  }

private:
  // A source file and a position in it.
  using SourceName = std::pair<std::string, std::size_t>;
  enum class Recheck { Compare, Callers, Program };
  struct Body {
    std::size_t name = 0;
    CheckedPackageFunction checked;
    Recheck recheck = Recheck::Compare;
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
    // Last line used by an observer that cannot be recompiled on its own.
    std::size_t lastUnboundSourceLine = 0;
    // Written location token and the declaration whose native code embeds it.
    std::vector<std::pair<std::size_t, std::size_t>> sourceObservers;
    // Only for the application's own files. Braces record the producer's
    // resolved source-input macro selection for these exact bytes.
    std::string text;
    std::vector<std::size_t> proceduralSourceGroups;
    std::vector<Body> bodies;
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
  using BodyName = std::pair<unsigned, std::string>;
  struct Defined {
    std::string symbol;
    bool raises = true;
    SourceName source;
    // The dispatcher uses an empty selector. Named test wrappers use theirs.
    std::optional<std::string> testSelector;
    std::string facts;
  };

  [[nodiscard]] bool
  checkDiagnosticPointers(const FrontendResult &,
                          const std::set<BodyName> &compiled,
                          const std::set<BodyName> &reverifiedFormers);
  [[nodiscard]] bool matchStorage(const FrontendResult &,
                                  const PersistentInstanceIdentities &,
                                  std::map<SymbolId, SymbolId> &symbols);
  [[nodiscard]] bool read();
  [[nodiscard]] const SourceText *read(const std::string &path);
  [[nodiscard]] bool findEdits(const Unit &, const std::string &text);
  [[nodiscard]] bool edit(const std::string &path, const SourceFunction &);
  void restore(const Unit &, const Body &, std::size_t position);
  [[nodiscard]] bool expandPending(bool closeCallers = false);
  [[nodiscard]] bool affect(const SourceFunction &,
                            const std::string &path = {});
  [[nodiscard]] bool redeclare(const SourceFunction &);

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
  // Nothing if the last complete build could not name them.
  std::optional<IndirectTargets> indirect_;
  std::optional<DiagnosticPointerReceipt> diagnosticPointers_;
  std::map<std::string, std::string> adapterStorage_;
  // Nonempty only for a complete, uniquely named zero-storage closure.
  std::set<BodyName> pointerClosure_;
  bool startsThreads_ = false;
  bool runsTasks_ = false;
  LlvmBaseDefinitions base_;
  FailureTable failures_;
  std::vector<std::string> objects_;
  const SourceManager *sources_ = nullptr;
  std::map<std::string, std::vector<std::size_t>> currentSourceGroups_;
  std::map<std::string, std::optional<SourceText>> read_;
  std::set<std::string> changedUnits_;
  // Callees with checked uses the source index cannot locate.
  std::set<std::string> opaqueCallees_;
  // The functions to compile, and the names whose users are among them.
  std::set<SourceName> edited_;
  std::map<SourceName, Recheck> unrecorded_;
  std::vector<SourceName> pending_;
  std::set<std::string> affected_;
  std::set<SourceName> propagated_;
  bool redeclared_ = false;
  // Functions that are gone, by their old positions.
  std::set<SourceName> removed_;
  bool widened_ = false;
  // Where each recorded function is now.
  std::map<SourceName, CheckedPackageFunction> checked_;
  std::map<std::string, std::map<std::size_t, std::size_t>> kept_;
  // Where the rest of each changed file is now.
  std::map<std::string, std::vector<MovedSource>> remains_;
  std::vector<MovedSource> moved_;
  std::vector<Diagnostic> warnings_;
  std::string outcome_;
};

} // namespace lang::driver::detail
