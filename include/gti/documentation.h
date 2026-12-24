#pragma once

#include "gti/frontend.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

inline constexpr std::string_view documentationIndexSchema =
    "gti.documentation-index";
inline constexpr std::uint32_t documentationIndexSchemaVersion = 1;

enum class DocumentationKind {
  Namespace,
  NamespaceAlias,
  Concept,
  TypeAlias,
  Class,
  Struct,
  Interface,
  Union,
  Enum,
  Enumerator,
  Constructor,
  Destructor,
  Function,
  Method,
  Operator,
  Field,
  GlobalVariable,
  Macro,
};

[[nodiscard]] std::string_view documentationKindName(DocumentationKind kind);

struct DocumentationSource {
  // Stable source-loader identity such as "std/vector". Physical checkout
  // paths and snapshot-local SourceUnitIds deliberately do not cross this
  // boundary.
  std::string unit;
  std::size_t line = 1;
  std::size_t start = 0;
  std::size_t end = 0;

  friend bool operator==(const DocumentationSource &,
                         const DocumentationSource &) = default;
};

struct DocumentationTraits {
  std::string ownership;
  std::string drop;
  bool copyable = false;
  bool movable = false;
  bool copyAssignable = false;
  bool moveAssignable = false;
  bool containsBorrowedState = false;
  bool transferCapable = false;
  bool shareCapable = false;

  friend bool operator==(const DocumentationTraits &,
                         const DocumentationTraits &) = default;
};

// One nominal name inside a presented text. targetKey is the referenced
// declaration's key, or empty when it is not part of the index.
struct DocumentationReference {
  std::size_t offset = 0;
  std::size_t length = 0;
  std::string targetKey;

  friend bool operator==(const DocumentationReference &,
                         const DocumentationReference &) = default;
};

struct DocumentationText {
  std::string text;
  std::vector<DocumentationReference> references;
  // Set only for a protocol concept's members, which have no declaration of
  // their own in the index.
  std::optional<std::string> documentationMarkdown;

  friend bool operator==(const DocumentationText &,
                         const DocumentationText &) = default;
};

// Facts recorded only for package indexes. The standard-library index and its
// serialized form never carry them.
struct DocumentationPackageFacts {
  std::string packageIdentity;
  // Name of the containing module or executable root. Display only: a target
  // may share a module's name.
  std::string module;
  // DocumentationModule::key of that module.
  std::string moduleKey;
  // Key of the enclosing type, or of the enumerator for a payload field.
  std::string ownerKey;
  std::string access = "public";
  // False for a declaration shown only because private ones were requested.
  bool exported = true;
  // The signature as shown in package pages. Unlike the canonical signature it
  // spells constexpr, initializers, default arguments, bases, and overriding.
  DocumentationText presentation;
  std::vector<DocumentationText> bases;
  std::optional<std::string> value;
  // Protocol concept members, in authored order.
  std::vector<DocumentationText> associatedTypes;
  std::vector<DocumentationText> operations;
  bool constant = false;
  bool virtualMember = false;
  bool pureVirtual = false;
  bool overriding = false;
  bool abstractType = false;
  // The type has members this index omits because they are not public.
  bool hiddenMembers = false;

  friend bool operator==(const DocumentationPackageFacts &,
                         const DocumentationPackageFacts &) = default;
};

struct DocumentationPackage {
  std::string identity;
  std::string name;
  std::string version;
  std::string description;
  std::string license;
  // Selected package only; empty when it has no README.
  std::string readmeMarkdown;
  std::vector<std::string> dependencies; // identities
  bool selected = false;

  friend bool operator==(const DocumentationPackage &,
                         const DocumentationPackage &) = default;
};

struct DocumentationModule {
  // Identity of the interface or root source unit; unique in the index.
  std::string key;
  std::string packageIdentity;
  // Declared name, or the first target of an executable root.
  std::string name;
  // Spelling a consumer imports. Empty when the package's default module
  // re-exports this one, or when no import can name it.
  std::string importName;
  // Source units that make up the module, interface first.
  std::vector<std::string> units;
  std::optional<std::string> documentationMarkdown;
  std::vector<std::string> reexports; // module names
  bool executable = false;
  // Executable targets that start from this unit, sorted.
  std::vector<std::string> targets;

  friend bool operator==(const DocumentationModule &,
                         const DocumentationModule &) = default;
};

// A `for concept` block, listed on both the concept and its nominal arguments.
struct DocumentationConformance {
  std::string packageIdentity;
  std::string module;
  // Names no listed module when the block is in an internal file.
  std::string moduleKey;
  std::string conceptKey; // empty when the concept is not indexed
  std::vector<std::string> argumentKeys;
  DocumentationText presentation;
  std::optional<std::string> documentationMarkdown;
  DocumentationSource source;

  friend bool operator==(const DocumentationConformance &,
                         const DocumentationConformance &) = default;
};

// Source text of the selected package, for source pages. Never serialized.
struct DocumentationSourceFile {
  std::string unit;
  std::string packageIdentity;
  std::string relativePath;
  std::string text;

  friend bool operator==(const DocumentationSourceFile &,
                         const DocumentationSourceFile &) = default;
};

// Pointer-free, deterministic presentation data derived from one valid
// frontend snapshot. key identifies one declaration/overload; groupKey
// identifies the reference-page group that may contain several overloads.
// Neither key is a compiler identity and neither should be treated as a URL.
struct DocumentationDeclaration {
  std::string key;
  std::string groupKey;
  DocumentationKind kind = DocumentationKind::GlobalVariable;
  std::string name;
  std::string qualifiedName;
  std::optional<std::string> ownerQualifiedName;
  std::optional<std::string> signature;
  std::optional<std::string> documentationMarkdown;
  std::optional<DocumentationTraits> traits;
  DocumentationSource source;
  bool mutableBinding = false;
  bool staticMember = false;
  std::optional<DocumentationPackageFacts> package;

  friend bool operator==(const DocumentationDeclaration &,
                         const DocumentationDeclaration &) = default;
};

struct DocumentationIndex {
  std::uint32_t version = documentationIndexSchemaVersion;
  // Set for a project package; empty for the historical standard-library index.
  std::string packageName;
  std::string packageVersion;
  std::vector<DocumentationDeclaration> declarations;
  // Package indexes only.
  std::vector<DocumentationPackage> packages;
  std::vector<DocumentationModule> modules;
  std::vector<DocumentationConformance> conformances;
  std::vector<DocumentationSourceFile> sources;

  friend bool operator==(const DocumentationIndex &,
                         const DocumentationIndex &) = default;
};

struct DocumentationIndexResult {
  DocumentationIndex index;
  std::vector<std::string> errors;

  [[nodiscard]] bool valid() const { return errors.empty(); }
};

// The source file an executable target starts from. Its declarations are
// documented although no module exports them.
struct DocumentationProgram {
  std::string name;
  bool executable = true;
};

class DocumentationQueries {
public:
  // Projects only public declarations owned by loaded standard-library
  // source units. The frontend must have completed valid semantic analysis
  // with tooling occurrences enabled so exact declaration signatures remain
  // available.
  [[nodiscard]] DocumentationIndexResult
  standardLibraryIndex(const FrontendResult &snapshot) const;

  // Projects declarations owned by the selected package, and optionally its
  // loaded dependencies. Public declarations are the exported ones of modules
  // reachable from a registered module. includePrivate adds the rest of the
  // selected package. program names the analyzed entry unit when that unit is
  // itself documented rather than an importing consumer.
  [[nodiscard]] DocumentationIndexResult packageIndex(
      const FrontendResult &snapshot, std::string_view selectedIdentity,
      bool includePrivate, bool includeDependencies,
      const std::optional<DocumentationProgram> &program = std::nullopt) const;
};

// Joins the indexes of one package's separately analyzed roots. Equal keys are
// kept once and a reopened namespace becomes one declaration per package.
[[nodiscard]] DocumentationIndex
combinePackageIndexes(std::vector<DocumentationIndex> indexes);

// The serialized representation intentionally omits timestamps, checkout
// paths, SymbolIds, and all AST addresses, so identical source snapshots
// produce byte-identical output on every machine.
[[nodiscard]] std::string
serializeDocumentationIndexJson(const DocumentationIndex &index);

} // namespace lang
