#pragma once

#include "gti/compiled_interface_names.h"
#include "gti/implementation_facts.h"
#include "gti/macro_inputs.h"
#include "gti/region_relations.h"
#include "gti/source_owner.h"

#include "gti/diagnostic.h"
#include "gti/lifetime_names.h"
#include "gti/token.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lang {
struct ApplicationLambdas;
struct LambdaNames;

class SourceOwnerRegistry;
struct CompiledTemplateModule;
struct ApplicationDemandGraph;
struct ApplicationInstanceRequests;

using SourceUnitId = std::size_t;
using ModuleId = std::size_t;

// A language identity shared by an interface and its registered definitions.
// SourceUnitId remains the identity of a file (including source-local statics).
// Trust and physical containment belong to source ownership, not ModuleId.
struct SourceModule {
  ModuleId id = 0;
  std::string ownerIdentity;
  std::string name;
  SourceUnitId interfaceUnit = 0;
};

enum class SourceDependencyKind {
  Prelude,
  Import,
  ExportImport,
};

enum class SourceUnitRole {
  Application,
  Prelude,
  StandardLibrary,
};

enum class ConfigurationTokenKind {
  Operator,
  Flag,
};

struct ConfigurationToken {
  ConfigurationTokenKind kind = ConfigurationTokenKind::Flag;
  SourceSpan span;
};

struct SourceDependency {
  SourceUnitId source = 0;
  SourceUnitId target = 0;
  SourceDependencyKind kind = SourceDependencyKind::Import;
  std::optional<SourceSpan> directive;
  std::string includeSpelling;
  std::size_t includeOccurrence = 0;
};

enum class SourceImportResolution { Resolved, Unresolved, Incomplete };

// Source loading retains imports independently of successful resolution so
// compiler queries can explain incomplete documents using the same graph.
struct SourceImport {
  SourceUnitId requester = 0;
  SourceSpan declaration;
  SourceSpan name;
  std::string spelling;
  std::vector<std::string> segments;
  std::vector<SourceSpan> segmentSpans;
  std::optional<std::string> completionPrefix;
  bool quoted = false;
  bool reexport = false;
  // Authorized canonical lookup, including an interface that does not yet
  // exist. Editors track its creation/overlay without inventing a target.
  std::optional<std::filesystem::path> lookupPath;
  // Authored path is retained even when a symlink target is missing or denied.
  // It is a notification key only; it never authorizes reading source text.
  std::optional<std::filesystem::path> authoredLookupPath;
  std::optional<SourceUnitId> target;
  SourceImportResolution resolution = SourceImportResolution::Unresolved;
};

// One authored compile-time file input. Its exact bytes are shared across
// the source graph, static array initialization, and build identity.
struct EmbeddedFile {
  Token keyword;
  std::size_t storageOffset = 0;
  std::string spelling;
  std::filesystem::path lookupPath;
  std::filesystem::path path;
  std::shared_ptr<const std::string> bytes;
  std::uint64_t digest = 0;
  std::string error;

  [[nodiscard]] static std::string storageIdentifier(std::size_t offset);
  [[nodiscard]] Token storageName() const;
};

// Portable results of checking a function body. Formal indices are local to
// the declaration. No compiler session IDs or authority come from the package.
struct CheckedPackageTypes;
struct CheckedPackageFunction {
  bool requiresCThreadRuntime = false;
  // Only defer a borrowed result when the signature recreates its proven
  // suppliers.
  std::string borrowContract;
  // The producer exported this definition's only instance as a native entry,
  // and a caller reads no body fact that the row does not carry. A consumer
  // that binds it need not analyse it, unless it runs before main or after it
  // and may access program storage.
  bool nativeEntry = false;
  bool accessesStorage = false;

  friend bool operator==(const CheckedPackageFunction &,
                         const CheckedPackageFunction &) = default;
};
using CheckedPackageFunctions = std::map<std::size_t, CheckedPackageFunction>;

// A file, and where in it the name of a declaration is.
using BodyPlace = std::pair<std::string, std::size_t>;
// A function whose body another body's check asked for.
struct BodyAsk {
  BodyPlace body;
  // That body was being checked, so that not all it does was known.
  bool unfinished = false;
  friend bool operator==(const BodyAsk &, const BodyAsk &) = default;
};
// In the order in which each body asked for them.
using BodyAsks = std::map<BodyPlace, std::vector<BodyAsk>>;

// A body that the application's last build checked, by the position of its
// name. Its signature states everything else that a caller takes from it.
struct CheckedBody {
  // Whether the rest says all that the check found. Otherwise what needs the
  // body checks it again.
  bool complete = true;
  // The parameter that every return moves out, if there is one.
  std::optional<std::size_t> movedParameter;
  bool requiresCThreadRuntime = false;
  // Whether it works on syntax, so that only a macro can run it.
  bool proceduralOnly = false;
  // The parameters whose text the result holds, and its fields that do.
  std::vector<std::pair<std::size_t, std::string>> publishedText;
  // What it does with the callables that it is given, if its declaration does
  // not say. See `writeCallables`.
  std::vector<std::string> callables;

  friend bool operator==(const CheckedBody &, const CheckedBody &) = default;
};
using CheckedBodies = std::map<std::size_t, CheckedBody>;

// A static or thread-local variable that a function declares for itself. What
// uses it names it, also where the function's body is not checked again.
struct DeclaredStatic {
  std::size_t start = 0;
  std::size_t end = 0;
  int line = 0;
  std::string name;
  std::string qualifiedName;
  // The function whose body declares it, or nothing.
  std::string function;
  bool threadLocal = false;
  bool text = false;
  // The program storage that initializing it uses, for a thread-local one.
  std::set<std::string> initializer;

  friend bool operator==(const DeclaredStatic &,
                         const DeclaredStatic &) = default;
};

// An index into one locally verified object. A symbol addresses both a
// concrete instance and its portable call contract within this package.
struct CheckedPackageEntries {
  std::string scope;
  std::set<std::string> symbols;
  PackageStorageEffects storage;
  PackageRetentions retentions;
  PackageRelations relations;
  // Authenticated producer inventory, not a final-link verdict. Absence is
  // unknown, distinct from a present inventory with no bodies or conversions.
  std::optional<RegionLinkInventory> regionLinkInventory;
  // Exact rows for all inventory bodies, including private/structural bodies.
  // Separate from the exported-symbol relations used by ordinary native calls.
  PackageRelations regionLinkRows;
  // The compiler's own installation supplied this object, so any target may
  // bind it, including one that checks every package body from source.
  bool toolchain = false;
  // The application's own previous build supplied this object. Its functions
  // keep their private native names, and the functions edited since (source
  // and name position) are compiled again.
  bool application = false;
  std::map<std::string, std::string> definitions;
  // Instead of `storage`, each part of it that one of the application's
  // functions uses, as ApplicationStorageNames writes it.
  std::map<std::string, std::set<std::string>> accesses;
  // By where it is, what each body that is not generic uses of it, itself or in
  // what it calls. One that is not here is edited, or was not compiled.
  std::map<std::pair<std::string, std::size_t>, std::set<std::string>>
      storageAt;
  // Those of `symbols` that cannot fail. The code that is kept calls them that
  // way, so a package's copy, whose callers must check for a failure, cannot
  // stand in for one.
  std::set<std::string> unfailing;
  // The parameters that an application function calls at most once.
  std::map<std::string, std::set<std::size_t>> once;
  // For an application's previous build: each dynamic view's implementations
  // by persistent class shape, true when the implementation cannot carry a
  // checked borrow (see ApplicationInventory). An edited program that omits
  // the code creating one still assumes it.
  std::map<std::string, ImplementationSet> implementations;
  // Whether the previous build recorded them.
  bool inventoryKnown = false;
  // What destroying each view runs: destructors by persistent identity, with
  // what they do unless a package has them, and the views that the
  // implementations destroy in turn.
  struct ViewCleanup {
    // Whether that is all.
    bool known = true;
    std::map<std::string, std::string> destructors;
    std::set<std::string> views;
  };
  std::map<std::string, ViewCleanup> viewCleanups;
  // Diagnostic-only class demands remain distinct from executable targets.
  // A demand graph must authenticate them before an edit can rely on them.
  std::map<std::string, ImplementationSet> diagnosticImplementations;
  // An absent inventory is unknown, distinct from a checked empty one.
  bool diagnosticInventoryKnown = false;
  // A separate diagnostic HIR contained bodies omitted from executable MIR.
  bool diagnosticSuffixPresent = false;
  std::shared_ptr<const ApplicationDemandGraph> applicationDemands;
  // The functions and lambdas whose address the previous build takes in code
  // that an edited program omits, by kind and persistent identity, and the
  // storage that each uses.
  std::map<std::pair<unsigned, std::string>, std::set<std::string>>
      pointerTargets;
  std::shared_ptr<const LambdaNames> lambdaNames;
  // Those of the edited functions that no edit has changed.
  std::shared_ptr<const ApplicationLambdas> lambdas;
  std::set<std::pair<std::string, std::size_t>> edited;
  // Those of instances, and of bodies that `edited` cannot name.
  std::shared_ptr<const ApplicationInstanceRequests> requested;
  // By file, what the previous build checked and no edit has changed since.
  std::map<std::string, std::shared_ptr<const CheckedBodies>> bodies;
  // By file, those of the functions that no edit has changed since.
  std::map<std::string, std::vector<DeclaredStatic>> statics;
  // What the previous build's check of each body asked for, by where its name
  // is now. See CheckedLambda for lambdas.
  BodyAsks asks;
  // The previous build's program starts C threads, maybe in a body that an
  // edited program omits.
  bool startsThreads = false;
  std::map<std::string, std::shared_ptr<const CheckedPackageFunctions>> checked;
};
struct SourceUnit {
  SourceUnitId id = 0;
  ModuleId moduleId = 0;
  std::filesystem::path path;
  // Post-directive tokens for the parser. Unchanged units share them with
  // the frontend cache, so they are immutable here.
  std::shared_ptr<const std::vector<Token>> tokens;
  // Exact source-text identity used by caches after loading. A zero digest
  // means the graph was supplied by a caller that did not establish one.
  std::uint64_t sourceDigest = 0;
  // Identity of the exact token stream presented to this unit's parser after
  // includes and configuration directives have been resolved. This changes
  // when dependency-provided flags select different syntax even if this
  // unit's own source bytes do not.
  std::uint64_t syntaxDigest = 0;
  // Token-granular inactive source spans are retained after parsing so editor
  // tooling can fade unselected branches without analysing them semantically.
  std::vector<SourceSpan> inactiveSpans;
  // Configuration syntax is resolved by the source loader before semantic
  // analysis. Retain its exact roles so tooling does not need to reconstruct
  // directive grammar from neighbouring lexical tokens.
  std::vector<ConfigurationToken> configurationTokens;
  // Proven from the complete lexical stream before directive processing.
  // Missing lexical evidence keeps the entire unit in a producer proof.
  // A #macro declaration is ordinary syntax, not a configuration directive.
  bool hashDirectiveFree = false;
  // Half-open byte ranges of prose, excluding all GTI interpolation groups.
  // Survives transfer of the unit tokens to the parser.
  std::vector<std::pair<std::size_t, std::size_t>> proceduralText;
  // Ascending byte offsets of each written invocation brace the loader
  // scanned as source input. Every other selected brace was scanned as
  // tokens. An edited copy of this unit replays these choices.
  std::vector<std::size_t> proceduralSourceGroups;
  // Source-level interfaces only; no backend or binary-module identity.
  std::optional<Token> moduleDeclaration;
  std::optional<SourceSpan> moduleDeclarationSpan;
  std::optional<Token> implementationDeclaration;
  std::optional<SourceSpan> implementationDeclarationSpan;
  // True only when the current parser inputs and any restored bodies
  // establish no explicit macro invocation sites in this unit.
  bool stagedMacroCallsKnownAbsent = false;
  // Parser-derived declaration ranges carrying an explicit/inherited export.
  // Namespace names are retained separately so exporting one child does not
  // expose its private siblings. Invalid exports are rejected by semantics.
  std::vector<SourceSpan> exportedDeclarations;
  std::vector<SourceSpan> exportedNamespaces;
  std::size_t declarationStart = 0;
  std::size_t declarationCount = 0;
  // The parser's lexical resolution of this unit's region names; null when
  // the unit writes none.
  std::shared_ptr<const LifetimeNames> lifetimeNames;
  std::optional<std::string> standardLibraryName;
  // Present for application units loaded through a manifest-owned package
  // graph. Package provenance is never compiler trust; it supplies stable
  // cache identity and direct package-include lookup only.
  std::optional<std::string> packageIdentity;
  std::optional<std::string> packageRelativePath;
  SourceUnitRole role = SourceUnitRole::Application;
  bool entry = false;
  bool prelude = false;
  // Driver-supplied, validated scalar metadata projected into declarations.
  // This admits no trusted capabilities and never comes from source syntax.
  bool compiledScalarInterface = false;
  // The driver matched this unit's full closure to a local, warning-free
  // package verification. This only affects scheduling unreachable bodies.
  bool verifiedPackageBodies = false;
  // Content identities of the validated archives supplying this unit's
  // checked declarations, receipts and staged programs, in resolution order.
  // A dependency whose bodies are only scheduled elsewhere supplies no rows.
  std::vector<std::string> checkedPackageRecords;
  // A previous build of this application verified every body in this unit,
  // except the functions edited since.
  bool recordedBodies = false;
  // A library that this program links was built from these sources.
  bool prebuilt = false;
  std::vector<std::shared_ptr<const CheckedPackageEntries>> packageEntries;
  std::shared_ptr<const CheckedPackageFunctions> checkedFunctions;
  std::shared_ptr<const CheckedPackageTypes> checkedTypes;
  // The bodies of this unit that the last build of this application checked
  // and nothing has changed since.
  std::shared_ptr<const CheckedBodies> recordedChecks;
  std::vector<DeclaredStatic> recordedStatics;
  // Sorted function-name byte offsets in the admitted, generated facade.
  CompiledDeclarationFacts compiledDeclarations;
  std::vector<EmbeddedFile> embeddedFiles;
  // Which of the embedded files the storage of this name is for. Unlike the
  // name, this stays when the code that embeds them moves.
  [[nodiscard]] std::optional<std::size_t>
  embeddedStorage(std::string_view name) const;
  std::shared_ptr<const CompiledTemplateModule> compiledTemplate;
  // Strong identity of this unit's admitted syntax before its tokens are
  // consumed. Set only for a build that can restore staged macro programs.
  std::string stagedMacroSourceKey;
  // Optional parser-owned fingerprints for disjoint procedural definitions.
  // Always keep the whole source key above for all other consumers.
  struct MacroDefinition {
    std::string key;
    // Byte position in the outline with all procedural interiors omitted.
    std::size_t name = 0;
    std::size_t begin = 0, end = 0;
    int lines = 0;
  };
  using MacroDefinitions = std::map<std::size_t, MacroDefinition>;
  std::shared_ptr<const MacroDefinitions> stagedMacroDefinitions;
};

// Loading provenance, not a dependency or visibility edge. An interface may
// register private implementation roots which themselves import that interface.
struct SourceImplementation {
  SourceUnitId interfaceUnit = 0;
  SourceUnitId implementationUnit = 0;
};

class SourceGraph {
public:
  [[nodiscard]] SourceUnitId entryUnit() const;
  [[nodiscard]] const std::vector<SourceUnit> &sourceUnits() const;
  [[nodiscard]] const std::vector<SourceModule> &sourceModules() const;
  [[nodiscard]] const SourceModule *findModule(ModuleId id) const;
  [[nodiscard]] ModuleId moduleForUnit(SourceUnitId id) const;
  [[nodiscard]] bool sameModule(SourceUnitId left, SourceUnitId right) const;
  [[nodiscard]] const std::vector<SourceImport> &imports() const;
  [[nodiscard]] const SourceImport *namedImportAt(SourceUnitId requester,
                                                  std::size_t byteOffset) const;
  [[nodiscard]] const std::shared_ptr<const SourceOwnerRegistry> &
  sourceOwners() const;
  // The build's procedural file-input snapshot (RFC 0018), shared by every
  // copy of this graph and every worker. Null for a graph that no source
  // loader produced.
  [[nodiscard]] MacroInputSnapshot *macroInputs() const {
    return macroInputSnapshot.get();
  }
  // Shared, so a driver can read what the build observed after compilation
  // has consumed the graph.
  [[nodiscard]] std::shared_ptr<MacroInputSnapshot> sharedMacroInputs() const {
    return macroInputSnapshot;
  }
  [[nodiscard]] const std::vector<SourceDependency> &dependencyEdges() const;
  [[nodiscard]] const std::vector<SourceImplementation> &
  moduleImplementations() const;
  [[nodiscard]] const std::vector<SourceUnitId> &preludeRoots() const;
  // Complete definition-site domain, including private imports of helpers
  // and implementation partners in either direction.
  [[nodiscard]] std::unordered_set<SourceUnitId>
  proceduralDependencies(SourceUnitId definition) const;
  [[nodiscard]] const SourceUnit *findUnit(SourceUnitId id) const;
  [[nodiscard]] SourceUnitId sourceUnitForPath(std::string_view path) const;
  [[nodiscard]] bool isCompilerTrusted(SourceUnitId id) const;
  // Whether someone building this program can edit the unit: it belongs to the
  // program's own package, or to another one that is a folder on this machine.
  // A library that was built from the unit has to be built again first.
  [[nodiscard]] bool isEditable(const SourceUnit &unit) const;
  void markPrebuilt(SourceUnitId id);
  // See CheckedPackageEntries.
  [[nodiscard]] const std::shared_ptr<const CheckedPackageEntries> &
  recordedEntries() const {
    return recorded;
  }
  [[nodiscard]] bool isVisible(SourceUnitId requester,
                               SourceUnitId declaration) const;
  // Only direct imports in the written prefix participate. Re-exported
  // interfaces have already been loaded in full by that point.
  [[nodiscard]] bool isVisibleBefore(SourceUnitId requester,
                                     SourceUnitId declaration,
                                     std::size_t offset) const;
  [[nodiscard]] bool isDeclarationVisible(SourceUnitId requester,
                                          SourceUnitId declaration,
                                          std::size_t nameOffset) const;
  // The same, given that the requester sees the declaring unit.
  [[nodiscard]] bool isDeclarationOffered(SourceUnitId requester,
                                          SourceUnitId declaration,
                                          std::size_t nameOffset) const;
  [[nodiscard]] bool isExported(SourceUnitId declaration,
                                std::size_t nameOffset) const;
  [[nodiscard]] std::vector<SourceUnitId> compilationOrder() const;

  void markCompiledScalarInterface(SourceUnitId id,
                                   CompiledDeclarationFacts = {});
  void
  markVerifiedPackageBodies(SourceUnitId,
                            std::shared_ptr<const CheckedPackageFunctions>,
                            std::shared_ptr<const CheckedPackageTypes> types,
                            std::string_view record = {});
  void attachPackageEntries(SourceUnitId,
                            std::shared_ptr<const CheckedPackageEntries>);
  // Binds every unit's unedited functions to the previous build's.
  void attachApplicationEntries(std::shared_ptr<const CheckedPackageEntries>);
  void clearVerifiedPackageBodies(bool keepToolchainEntries = false);
  // What an edited program calls its lambdas.
  void setLambdaNames(std::shared_ptr<const LambdaNames> names) {
    keptLambdaNames = std::move(names);
  }
  [[nodiscard]] const std::shared_ptr<const LambdaNames> &lambdaNames() const {
    return keptLambdaNames;
  }
  // Those that an edited program need not check again. Null if there are none.
  [[nodiscard]] const std::shared_ptr<const ApplicationLambdas> &
  checkedLambdas() const {
    return keptLambdas;
  }
  // The application's own previous build, if an edit of it is checked.
  [[nodiscard]] const CheckedPackageEntries *recordedApplication() const {
    return recorded.get();
  }
  void attachCompiledTemplate(SourceUnitId,
                              std::shared_ptr<const CompiledTemplateModule>);

private:
  friend class Frontend;
  friend class SourceLoader;

  [[nodiscard]] SourceUnit *findUnit(SourceUnitId id);
  void clear();

  SourceUnitId
  addUnit(std::filesystem::path path, bool isEntry, bool isPrelude,
          std::optional<std::string> standardLibraryName = std::nullopt,
          SourceUnitRole role = SourceUnitRole::Application,
          std::optional<std::string> packageIdentity = std::nullopt,
          std::optional<std::string> packageRelativePath = std::nullopt);

  void addDependency(SourceDependency dependency);
  [[nodiscard]] std::span<const std::size_t>
  outgoingEdges(SourceUnitId unit) const;
  void addImport(SourceImport import);
  void setSourceOwners(std::shared_ptr<const SourceOwnerRegistry> owners);

  ModuleId registerModule(SourceUnitId interfaceUnit, std::string ownerIdentity,
                          std::string name);
  bool attachModuleImplementation(SourceUnitId interfaceUnit,
                                  SourceUnitId implementationUnit);

  void addPreludeRoot(SourceUnitId id);

  [[nodiscard]] bool hasDirectDependency(SourceUnitId source,
                                         SourceUnitId target) const;

  [[nodiscard]] bool hasDependencyPath(SourceUnitId source,
                                       SourceUnitId target) const;

  std::vector<SourceUnit> units;
  std::vector<SourceModule> modules;
  std::vector<SourceImport> sourceImports;
  std::shared_ptr<const SourceOwnerRegistry> owners;
  std::shared_ptr<MacroInputSnapshot> macroInputSnapshot;
  std::shared_ptr<const LambdaNames> keptLambdaNames;
  std::shared_ptr<const ApplicationLambdas> keptLambdas;
  std::shared_ptr<const CheckedPackageEntries> recorded;
  std::vector<SourceDependency> dependencies;
  // Indices remain valid when dependency storage grows or the graph is copied.
  std::vector<std::vector<std::size_t>> edgesBySource;
  std::vector<SourceUnitId> configuredPreludeRoots;
  std::vector<SourceImplementation> implementationRoots;
  std::unordered_map<std::string, SourceUnitId> unitsByPath;
  SourceUnitId entry = 0;
};

// The exact source-text identity recorded as `SourceUnit::sourceDigest` for
// loaded text. It is a stable FNV-1a digest, never zero in practice; callers
// that must not accept a collision compare the bytes as well.
[[nodiscard]] std::uint64_t sourceTextDigest(std::string_view source);

} // namespace lang
