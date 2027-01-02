#pragma once

#include "gti/environment.h"
#include "gti/frontend.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lang {

// Package reference pages show a declaration under its short name, with the
// facts the canonical signature leaves out. The callbacks supply spelling.
struct SignaturePresentation {
  SemanticTypePrinter::NominalDecorator nominal;
  std::function<std::string(const NamePath &)> conceptName;
  std::function<std::string(const Expr &)> defaultArgument;
};

class SignaturePrinter {
public:
  // The presentation, when present, must outlive the printer.
  explicit SignaturePrinter(
      const SemanticModel &semantics,
      const SignaturePresentation *presentation = nullptr);

  [[nodiscard]] std::string
  function(const FunctionInfo &info,
           const ResolvedCallInfo *selected = nullptr) const;
  [[nodiscard]] std::string nativeCall(const ResolvedCallInfo &selected,
                                       std::string_view name) const;
  [[nodiscard]] std::string
  forwardedMemberCall(const FunctionInfo &info,
                      const ResolvedCallInfo &selected,
                      std::string_view name) const;
  [[nodiscard]] std::string
  conceptSignature(const SymbolRecord &symbol,
                   const ConceptDecl *declaration) const;
  [[nodiscard]] std::string
  constructor(const ClassTypeInfo &owner,
              const ResolvedConstructionInfo &selected) const;
  [[nodiscard]] std::string constructor(const ClassTypeInfo &owner,
                                        const ConstructorInfo &info) const;
  [[nodiscard]] std::string classType(const ClassTypeInfo &info) const;
  [[nodiscard]] std::string baseType(const ClassBaseTypeInfo &base) const;
  [[nodiscard]] std::string enumType(const EnumTypeInfo &info) const;
  [[nodiscard]] std::string enumerator(const EnumTypeInfo &owner,
                                       std::string_view name) const;
  [[nodiscard]] std::string typeAlias(const TypeAliasInfo &info) const;
  [[nodiscard]] std::string binding(const SemanticOccurrence &occurrence) const;
  [[nodiscard]] std::string destructor(const DestructorInfo &info) const;
  [[nodiscard]] std::vector<std::string>
  parameterLabels(const std::vector<SemanticType> &parameterTypes,
                  const std::vector<Parameter> *parameters,
                  bool preservePackSyntax) const;

private:
  [[nodiscard]] static std::string path(const NamePath &name);
  [[nodiscard]] std::string functionName(const FunctionInfo &info) const;
  void appendTypes(std::string &result,
                   const std::vector<SemanticType> &arguments) const;
  void appendSelectedGenericArguments(
      std::string &result, const std::vector<GenericParameterInfo> &parameters,
      const std::vector<SemanticType> &typeArguments,
      const std::vector<CompileTimeValue> &valueArguments) const;
  void appendGenericParameters(
      std::string &result,
      const std::vector<GenericParameterInfo> &parameters) const;
  // Lifetimes are erased before semantic types (RFC 0004): a declaration's
  // written binders and region arguments supply their presentation.
  void appendSourceGenericParameters(
      std::string &result, const std::vector<GenericParameterInfo> &parameters,
      const std::vector<GenericParameter> &source) const;
  [[nodiscard]] std::string regionType(const SemanticType &type,
                                       const TypeRef *syntax) const;
  void appendParameters(std::string &result,
                        const std::vector<SemanticType> &parameterTypes,
                        const std::vector<Parameter> *parameters,
                        bool preservePackSyntax) const;
  void appendConceptApplication(std::string &result,
                                const ConceptApplication &application) const;
  [[nodiscard]] std::string conceptPath(const NamePath &name) const;
  // The name a signature gives its own declaration.
  [[nodiscard]] std::string declaredName(std::string_view qualifiedName) const;
  // The same for a class, which an exact specialization spells with its
  // arguments.
  [[nodiscard]] std::string className(const ClassTypeInfo &info) const;
  void appendRequirements(std::string &result, const FunctionInfo &info,
                          const ResolvedCallInfo *selected) const;
  void appendRequirements(
      std::string &result, const std::optional<RequiresClause> &requiresClause,
      const std::vector<AppliedConceptRequirement> &requirements) const;

  const SemanticModel &semantics;
  const SignaturePresentation *presentation;
  SemanticTypePrinter types;
};

struct HoverInfo {
  SourceSpan range;
  std::string signature;
  std::optional<std::string> documentationMarkdown;
  std::vector<std::string> notes;
};

// Read-only explanatory source, never an input to lowering or execution.
// All text/spans are owned values; no snapshot AST pointers escape the query.
struct MacroExpansionInfo {
  SourceSpan invocation;
  SourceSpan declaration;
  std::string text;
  bool truncated = false;
};

struct DefinitionInfo {
  SymbolId symbol = 0;
  SourceSpan origin;
  SourceSpan target;
  // A generated call navigates to its source, whose body may be inactive.
  bool generated = false;
};

struct ReferenceSite {
  SourceSpan span;
  OccurrenceRole roles = OccurrenceRole::None;
};

struct ReferencesInfo {
  SymbolId symbol = 0;
  // Exact-name occurrence ranges across every source unit of the snapshot,
  // deduplicated and ordered by source then offset.
  std::vector<ReferenceSite> sites;
};

struct RenamePreparation {
  SymbolId symbol = 0;
  SourceSpan origin;
  std::string placeholder;
};

struct RenameEdits {
  SymbolId symbol = 0;
  // Exact name ranges whose text is replaced by the new name.
  std::vector<SourceSpan> spans;
};

// Rename fails closed: `edits` is set only when the compiler can prove every
// reference to the symbol lies inside the current snapshot and the new name
// cannot collide with a visible spelling. `failure` carries the user-facing
// reason otherwise.
struct RenameOutcome {
  std::optional<RenameEdits> edits;
  std::string failure;
};

enum class DocumentSymbolKind {
  Namespace,
  Class,
  Struct,
  Interface,
  Union,
  Enum,
  Enumerator,
  Function,
  Method,
  Constructor,
  Destructor,
  Operator,
  Field,
  Variable,
  TypeAlias,
  Concept,
};

struct DocumentSymbolInfo {
  std::string name;
  std::string detail;
  DocumentSymbolKind kind = DocumentSymbolKind::Variable;
  // Full parser-recorded declaration extent and the exact name range.
  SourceSpan range;
  SourceSpan selectionRange;
  std::vector<DocumentSymbolInfo> children;
};

enum class CompletionCandidateKind {
  Snippet,
  Namespace,
  TypeAlias,
  Class,
  Struct,
  Enum,
  Enumerator,
  Function,
  Method,
  Field,
  Variable,
  Parameter,
  TypeParameter,
  LifetimeParameter,
};

// One presentable signature for the innermost call containing the query
// offset: the printed signature label, each parameter's label, the active
// argument index derived from the parser-recorded separators, and the
// selected callable's retained `///` documentation when present.
struct SignatureHelpInfo {
  std::string label;
  std::vector<std::string> parameterLabels;
  std::size_t activeParameter = 0;
  std::optional<std::string> documentationMarkdown;
};

struct CompletionCandidate {
  CompletionCandidateKind kind = CompletionCandidateKind::Variable;
  std::string label;
  std::string detail;
  std::string insertion;
  std::optional<std::string> snippet;
  std::string sortText;
  SourceSpan replacementRange;
  // The candidate symbol's retained `///` documentation — the same
  // compiler-owned value hover publishes; never a second comment store.
  std::optional<std::string> documentationMarkdown;
};

struct CompletionResult {
  std::vector<CompletionCandidate> candidates;
  bool isIncomplete = false;
  // A complete, directly authored qualified-name or member list can be
  // narrowed while the user extends the same identifier.
  std::optional<SourceSpan> qualifiedPrefix;
  // Checked matches beyond the visible protocol limit. Retention is bounded;
  // if all matches cannot be kept, qualifiedPrefix is absent.
  std::vector<CompletionCandidate> remainingQualifiedCandidates;
  // Embedded inputs use saved bytes even when an editor overlay is open.
  // Keep the compiler's captured bytes for exact checks on prefix reuse.
  std::vector<EmbeddedFile> embeddedInputs;
  // Exact loaded inputs let asynchronous adapters reject results when a
  // dependency changes before publication, including newly discovered imports.
  std::unordered_map<std::string, std::uint64_t> sourceDigests;
  // Missing lookups and authored symlink paths also participate in freshness.
  std::vector<std::filesystem::path> sourceLookupPaths;
};

struct CompletionInput {
  std::filesystem::path entryPath;
  std::string source;
  std::size_t byteOffset = 0;
  // Static templates are opt-in so plain symbol clients retain their complete
  // candidate budget and ranking, not a filtered/truncated snippet list.
  bool includeSnippets = false;
  bool retainQualifiedCandidates = false;
  TargetInfo target = TargetInfo::host();
  ConfigurationFlags configurationFlags;
  ConfigurationFlags declaredConfigurationFlags;
  EnvironmentSelection environment;
  RawPointerAuditMode rawPointerAudit = RawPointerAuditMode::Off;
  TrustedBodyAnalysis trustedBodies = TrustedBodyAnalysis::Complete;
  CompileLimits limits;
  std::vector<std::filesystem::path> preludePaths;
  std::unordered_map<std::string, std::string> sourceOverrides;
  std::vector<std::filesystem::path> standardLibraryRoots;
  std::vector<PackageSourceRoot> packageSourceRoots;
  FrontendWorkMetrics *workMetrics = nullptr;
  std::shared_ptr<FrontendCache> cache;
  std::shared_ptr<InstanceAnalysisCache> instanceCache;
  std::shared_ptr<SemanticPreambleCache> preambleCache;
  const std::atomic<bool> *cancellation = nullptr;
  std::unordered_map<std::string, std::uint64_t> sourceGenerations;
  std::unordered_map<std::string, std::uint64_t> sourceDigests;
  // See FrontendOptions::deferPreambleBuild. Completion never builds a
  // missing preamble; the editor's analysis schedules that build.
  bool deferPreambleBuild = false;
  // Match the diagnostic snapshot's semantic policy so its preamble can be
  // adopted. Entry and test contracts participate in semantic cache identity.
  ProgramRequest program;
  std::vector<DeclarationGenerationRegistration> generations;
  bool requireEntryPoint = false;
};

class LanguageQueries {
public:
  [[nodiscard]] std::vector<HoverInfo>
  declarationHovers(const FrontendResult &parsed,
                    const SemanticModel &model) const;
  [[nodiscard]] std::vector<HoverInfo>
  registeredDeclarationHovers(const FrontendResult &parsed,
                              const SemanticModel &model) const;

  [[nodiscard]] std::optional<HoverInfo> hover(const FrontendResult &snapshot,
                                               SourceUnitId sourceUnit,
                                               std::size_t byteOffset) const;
  [[nodiscard]] std::optional<MacroExpansionInfo>
  macroExpansion(const FrontendResult &snapshot, SourceUnitId sourceUnit,
                 std::size_t byteOffset) const;
  [[nodiscard]] std::optional<DefinitionInfo>
  definition(const FrontendResult &snapshot, SourceUnitId sourceUnit,
             std::size_t byteOffset) const;
  [[nodiscard]] std::optional<ReferencesInfo>
  references(const FrontendResult &snapshot, SourceUnitId sourceUnit,
             std::size_t byteOffset, bool includeDeclaration) const;
  [[nodiscard]] std::optional<RenamePreparation>
  prepareRename(const FrontendResult &snapshot, SourceUnitId sourceUnit,
                std::size_t byteOffset) const;
  [[nodiscard]] RenameOutcome rename(const FrontendResult &snapshot,
                                     SourceUnitId sourceUnit,
                                     std::size_t byteOffset,
                                     std::string_view newName) const;
  [[nodiscard]] std::vector<DocumentSymbolInfo>
  documentSymbols(const FrontendResult &snapshot,
                  SourceUnitId sourceUnit) const;

  [[nodiscard]] std::optional<SignatureHelpInfo>
  signatureHelp(const FrontendResult &snapshot, SourceUnitId sourceUnit,
                std::size_t byteOffset) const;
  [[nodiscard]] CompletionResult complete(const CompletionInput &input) const;
  // A scheduling hint for an in-flight marker. Only a compiler-produced
  // qualifiedPrefix can authorize actual reuse of semantic candidates.
  [[nodiscard]] static std::optional<std::size_t>
  extendedQualifiedCompletionOffset(std::string_view oldSource,
                                    std::size_t oldOffset,
                                    std::string_view source);
  // The caller must establish unchanged project and dependency inputs.
  [[nodiscard]] static std::optional<CompletionResult>
  narrowCompletion(const CompletionResult &previous, std::string_view oldSource,
                   std::string_view source, std::size_t byteOffset);
};

} // namespace lang
