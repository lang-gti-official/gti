#include "mir_body_verification_key.h"
#include "gti/diagnostic.h"
#include "gti/source_graph.h"
#include "mir_carrier_flow.h"
#include "mir_verification_queries.h"
#include "staged_syntax_identity.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/BLAKE3.h>

#include <concepts>
#include <set>
#include <string>
#include <type_traits>

namespace lang::mir_detail {
namespace {
// A receipt names the exact structural inputs to verifyMirBodyImpl. Encode
// logical values (including inactive proof fields), never object padding,
// process addresses or presentation text. Structured bindings intentionally
// require each concrete record's complete member list.
class BodyKeyWriter {
public:
  BodyKeyWriter() = default;
  BodyKeyWriter(const MirBody &body, const MirProgram *program)
      : placeSnapshot(body.placeDomain.snapshot),
        semanticSnapshot(program ? program->semanticSnapshot() : 0) {}
  BodyKeyWriter(const HirProgram &hir, const SourceGraph &graph,
                const SemanticModel &model)
      : placeSnapshot(hir.module().placeDomain.snapshot),
        semanticSnapshot(hir.analysisSeal().programSnapshot), graph(&graph) {
    maxBytes = 96 * 1024 * 1024;
    for (const auto *stmt : model.analysisSeal().activeStatements)
      canonical.insert(stmt);
  }
  llvm::SmallVector<char, 2048> bytes;
  bool complete = true;
  bool relativeSourceLabels = false;

  template <typename... T> void fields(const T &...values) {
    (write(values), ...);
  }

  template <std::same_as<bool> T> void write(T value) {
    bytes.push_back(value ? 1 : 0);
  }
  template <std::integral T>
    requires(!std::same_as<T, bool>)
  void write(T value) {
    auto remaining = static_cast<std::make_unsigned_t<T>>(value);
    while (remaining >= 0x80U) {
      bytes.push_back(static_cast<char>((remaining & 0x7fU) | 0x80U));
      remaining >>= 7U;
    }
    bytes.push_back(static_cast<char>(remaining));
  }
  template <typename T>
    requires std::is_enum_v<T>
  void write(T value) {
    write(static_cast<std::underlying_type_t<T>>(value));
  }
  void write(const std::string &value) { write(std::string_view(value)); }
  void write(std::string_view value) {
    write(value.size());
    if (value.size() > maxBytes || bytes.size() > maxBytes - value.size()) {
      complete = false;
      return;
    }
    bytes.append(value.begin(), value.end());
  }
  template <typename K, typename V> void write(const std::map<K, V> &values) {
    write(values.size());
    for (const auto &[key, value] : values) {
      if (!complete || bytes.size() > maxBytes) {
        complete = false;
        return;
      }
      fields(key, value);
    }
  }
  void write(std::monostate) {}
  void write(std::nullptr_t) {}
  void write(NullConstant) { static_assert(std::is_empty_v<NullConstant>); }
  template <typename... T> void write(const std::variant<T...> &value) {
    write(value.index());
    if (!value.valueless_by_exception())
      std::visit([&](const auto &item) { write(item); }, value);
  }
  template <typename T> void write(const std::vector<T> &values) {
    write(values.size());
    for (const auto &value : values) {
      if (!complete || bytes.size() > maxBytes) {
        complete = false;
        return;
      }
      if constexpr (std::same_as<T, bool>)
        write(static_cast<bool>(value));
      else
        write(value);
    }
  }
  template <typename T> void write(const std::optional<T> &value) {
    write(value.has_value());
    if (value)
      write(*value);
  }
  template <typename T> void write(const MirOptionalPayload<T> &value) {
    write(value.has_value());
    if (value)
      write(*value);
  }
  template <typename T> void write(const std::unique_ptr<T> &value) {
    write(bool(value));
    if (value)
      write(*value);
  }
  template <typename T> void write(const std::shared_ptr<T> &value) {
    write(bool(value));
    if (value) {
      if (++depth <= 128 && bytes.size() <= maxBytes && complete)
        write(*value);
      else
        complete = false;
      --depth;
    }
  }
  void write(const TokenSourceName &value) { write(value.text()); }
  void write(const LambdaTypeContext &value) { write(value.arguments()); }
  void write(const UpdateArithmeticDomain &value) { write(value.type()); }

  void write(const FunctionControlContract &value) {
    fields(value.declaration(), value.intrinsic(), value.neverReturns(),
           value.tracksCaller());
    // The declaration seal belongs to the semantic program. Some local
    // caller-location checks also compare it with the body's place domain.
    const auto id = value.snapshot();
    if (!semanticSnapshot || id != semanticSnapshot)
      complete = false;
    write(id == placeSnapshot);
  }
  // Keep ordinary function receipts small. A staged program may contain
  // many bodies; its caller supplies a separate bound for the entire key.
  std::size_t maxBytes = 4 * 1024 * 1024;

  template <class T, std::size_t N> void write(const std::array<T, N> &value) {
    for (const auto &element : value)
      write(element);
  }
  void write(const TargetDataLayout &layout) {
    fields(layout.supported(), layout.endianness(), layout.pointerWidthBits());
    for (std::size_t i = 0; i < targetScalarKindCount; ++i)
      write(layout.scalarLayout(static_cast<TargetScalarKind>(i)));
  }
  void write(const FailureMetadata &metadata) {
    fields(metadata.artifactIdentity(), metadata.descriptorBytes(),
           metadata.sourceUnits(), metadata.sites(), metadata.assignments(),
           metadata.callerAssignments(), metadata.callerOutcomes());
  }
  void write(const std::unordered_set<HirFunctionInstanceId> &imports) {
    std::vector<HirFunctionInstanceId> ordered(imports.begin(), imports.end());
    std::sort(ordered.begin(), ordered.end());
    write(ordered);
  }

  std::string finish(char tag) const {
    if (!complete || bytes.size() > maxBytes)
      return {};
    auto digest = llvm::BLAKE3::hash(llvm::ArrayRef(
        reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()));
    std::string key(1, tag);
    key.append(reinterpret_cast<const char *>(digest.data()), digest.size());
    return key;
  }

private:
  // Snapshot numbers are fresh per analysis. Within a verified body, their
  // meaning is equality with the current domain. Keep zero distinct and let
  // the normal verifier handle any reference to another snapshot.
  std::uint64_t placeSnapshot = 0;
  std::uint64_t semanticSnapshot = 0;
  const SourceGraph *graph = nullptr;
  // Preserve aliasing with process-independent ordinals. Unrelated object
  // categories can share an address (for instance, a first data member).
  std::unordered_map<const void *,
                     std::unordered_map<const void *, std::size_t>>
      syntaxNodes;
  std::size_t syntaxNodeCount = 0;
  std::set<std::string> sourceDependencies;
  std::unordered_set<const Stmt *> canonical;
  void sourceDependency(const std::string &name) {
    if (name.empty() || !graph) {
      complete = false;
      return;
    }
    const bool first = sourceDependencies.insert(name).second;
    write(first);
    if (!first)
      return;
    auto it =
        std::find_if(graph->sourceUnits().begin(), graph->sourceUnits().end(),
                     [&](const auto &u) { return u.path.string() == name; });
    if (it == graph->sourceUnits().end() || it->stagedMacroSourceKey.empty()) {
      complete = false;
      return;
    }
    fields(it->stagedMacroSourceKey, it->embeddedFiles.size());
    for (const auto &embedded : it->embeddedFiles) {
      if (!embedded.bytes) {
        complete = false;
        return;
      }
      fields(embedded.keyword, embedded.storageOffset, embedded.spelling,
             *embedded.bytes);
    }
  }
  template <class Syntax> void syntax(const Syntax &node) {
    StagedSyntaxOrigins origins{[this](const Token &token) {
                                  write(token);
                                  if (!token.source.text().empty())
                                    sourceDependency(token.source.text());
                                },
                                [this](const SourceSpan &span) {
                                  write(span);
                                  if (!span.source.empty())
                                    sourceDependency(span.source);
                                }};
    auto bytes = stagedSyntaxBytes(node, origins);
    if (bytes)
      write(*bytes);
    else
      complete = false;
  }
  template <class T> void write(const T *node) {
    if (!node) {
      write(size_t(0));
      return;
    }
    if constexpr (std::derived_from<T, Expr> && !std::same_as<T, Expr>) {
      write(static_cast<const Expr *>(node));
      return;
    } else if constexpr (std::derived_from<T, Stmt> && !std::same_as<T, Stmt>) {
      write(static_cast<const Stmt *>(node));
      return;
    }
    static const char schema = 0;
    auto [found, first] =
        syntaxNodes[&schema].emplace(node, syntaxNodeCount + 1);
    if (first)
      ++syntaxNodeCount;
    write(found->second);
    if (!first || !complete)
      return;
    if constexpr (std::derived_from<T, Expr>) {
      fields(node->exprKind(), node->writtenOrigin());
      syntax(*node);
    } else if constexpr (std::derived_from<T, Stmt>) {
      fields(node->stmtKind(), node->extent());
      if (node->extent())
        sourceDependency(node->extent()->source);
      if (const auto *v = stmtAs<VariableDecl>(node)) {
        // Range lowering synthesizes bindings without written statement spans.
        // Their type, initializer, origin and lowering roles are all
        // observable.
        write(unsigned(1));
        if (!v->name().source.text().empty())
          sourceDependency(v->name().source.text());
        fields(v->mutability(), v->type(), v->name(), v->initializer(),
               v->staticKeyword(), v->isRangeBinding(), v->constexprKeyword(),
               v->isRangeOwner(), v->isRangeIterator(), v->mutKeyword(),
               v->isRangeElementOwner(), v->linkage(), v->nativeLinkName(),
               v->threadLocalKeyword(), v->declarationAttributes());
      } else if (!node->extent()) {
        write(unsigned(2));
        syntax(*node);
      } else if (canonical.contains(node)) {
        write(unsigned(3));
        // These declaration objects belong to the current parsed program.
        // Bind their complete source, plus current body admission (a library
        // may supply a declaration before its body becomes available).
        if (const auto *f = stmtAs<FunctionDecl>(node))
          fields(f->name(), bool(f->body()), f->runtimeBinding(),
                 f->receiverMutability(), f->operatorName());
        else if (const auto *c = stmtAs<ConstructorDecl>(node))
          write(bool(c->body()));
        else if (const auto *d = stmtAs<DestructorDecl>(node))
          write(bool(d->body()));
      } else {
        write(unsigned(4));
        syntax(*node);
      }
    } else {
      write(*node);
    }
  }
  void write(const Expr &e) { write(&e); }
  void write(const Stmt &s) { write(&s); }
  template <class A, class B> void write(const std::pair<A, B> &v) {
    fields(v.first, v.second);
  }
  void write(const SemanticIntrinsicCallContractProof &p) {
    fields(p.source(), p.contract());
  }
  void write(const SemanticOwnerlessTextContractProof &p) {
    fields(p.source(), p.function(), p.parameters(), p.required(),
           p.requiredFields(), p.published());
    proofSnapshot(p.snapshot());
  }
  void write(const SemanticNoNormalBorrowResultProof &p) {
    fields(p.source(), p.call());
    proofSnapshot(p.snapshot());
  }
  void write(const SemanticContextualConstructionProof &p) {
    fields(p.source(), p.construction());
    proofSnapshot(p.snapshot());
  }
  void write(const SemanticCallerLocationProof &p) {
    fields(p.source(), p.origin());
    proofSnapshot(p.snapshot());
  }
  void write(const SemanticDirectInitializationProof &p) {
    fields(p.source(), p.producer(), p.type());
    proofSnapshot(p.snapshot());
  }
  void write(const SemanticImmediateVoidCompletionProof &p) {
    fields(p.source(), p.expression(), p.function());
    proofSnapshot(p.snapshot());
  }
  void write(const SemanticEmptyReturnConstructionProof &p) {
    fields(p.source(), p.construction(), p.unsafeConstruction(),
           p.immediateRequired(), p.immediateValue());
    proofSnapshot(p.snapshot());
  }
  void proofSnapshot(uint64_t id) {
    if (id != semanticSnapshot)
      complete = false;
  }
  void writeSnapshot(std::uint64_t id) {
    if (id && id != placeSnapshot)
      complete = false;
    write(id != 0);
  }
  void write(const PlaceDomain &domain) {
    const auto &[snapshotId, body, revision] = domain;
    writeSnapshot(snapshotId);
    fields(body, revision);
  }
  // HIR allocates values and statements from two separate program-wide
  // counters. Within a source function their labels identify producers,
  // consumers and expression roots by equality and order. Keep zero distinct
  // and encode the signed distance from the first nonzero label of each kind.
  // Binding, declaration, MIR and callee identities keep their exact values.
  enum class LabelSpace { Value, Statement };
  struct SourceLabel {
    LabelSpace space;
    std::size_t id;
  };
  struct SourceValues {
    const std::vector<HirValueId> &labels;
  };
  void write(SourceLabel label) {
    if (!relativeSourceLabels || label.id == 0) {
      write(label.id);
      return;
    }
    auto &anchor =
        label.space == LabelSpace::Value ? firstValue : firstStatement;
    if (!anchor)
      anchor = label.id;
    // Separate zero, positive and negative displacements without overflow.
    write(static_cast<unsigned>(label.id >= anchor ? 1 : 2));
    write(label.id >= anchor ? label.id - anchor : anchor - label.id);
  }
  void write(SourceValues values) {
    write(values.labels.size());
    for (auto id : values.labels) {
      if (!complete || bytes.size() > maxBytes) {
        complete = false;
        return;
      }
      write(SourceLabel{LabelSpace::Value, id});
    }
  }
  std::size_t firstValue = 0, firstStatement = 0;
  unsigned depth = 0;
#define MIR_RECEIPT_FIELDS(Type, ...)                                          \
  void write(const Type &record) {                                             \
    const auto &[__VA_ARGS__] = record;                                        \
    this->fields(__VA_ARGS__);                                                 \
  }

// Describe each record once. The first expansion decomposes every member,
// the second selects the identity space for just its HIR source fields.
#define MIR_PLAIN(name) name
#define MIR_SOURCE_VALUE(name)                                                 \
  SourceLabel { LabelSpace::Value, name }
#define MIR_SOURCE_STATEMENT(name)                                             \
  SourceLabel { LabelSpace::Statement, name }
#define MIR_SOURCE_VALUES(name)                                                \
  SourceValues { name }
#define MIR_LABELED_RECORD(Type, MEMBERS)                                      \
  void write(const Type &record) {                                             \
    const auto &[MEMBERS(MIR_PLAIN, MIR_PLAIN, MIR_PLAIN)] = record;           \
    this->fields(                                                              \
        MEMBERS(MIR_SOURCE_VALUE, MIR_SOURCE_STATEMENT, MIR_SOURCE_VALUES));   \
  }

#include "mir_staged_hir_fields.inc"
#include "mir_structural_fields.inc"
  MIR_RECEIPT_FIELDS(SourceDebugRecord<HirSourceDebugTables>, collection,
                     tables)
  void write(const HirSourceDebugTables &) { complete = false; }
  // Debug source tables carry independently sealed pointer mappings; miss
  // conservatively until they have their own portable identity.
  void write(const BindingDependency &) { complete = false; }
  void write(const AppliedConceptRequirement &) { complete = false; }
#undef MIR_LABELED_RECORD
#undef MIR_SOURCE_VALUES
#undef MIR_SOURCE_STATEMENT
#undef MIR_SOURCE_VALUE
#undef MIR_PLAIN
#undef MIR_RECEIPT_FIELDS
};
} // namespace

// Use absolute IDs and a common snapshot to preserve cross-body links. The
// staged input and reconstructed program have separate digest domains.
// Decompose even private fields exhaustively to make format changes explicit.
struct StagedProgramIdentity {
  static std::string input(const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SourceGraph &graph,
                           const SemanticModel &model) {
    BodyKeyWriter w(hir, graph, model);
    const auto &[FOREIGN, owners, native, valid, debug, execution, kind, seal,
                 enums, symbols, classes, functions, adapters, tasks, ctors,
                 dtors, lambdas, initialization, entry, embedding, module, tls,
                 sourceValues] = hir;
    // owners simply keep source nodes alive. The identity includes every
    // referenced node. The auxiliary reverse lookup index is not an input to
    // MIR construction. The analysis seal supplies target and source trust.
    w.fields(FOREIGN, native, valid, debug, execution, kind, seal.target,
             seal.sourceGraph, enums, symbols, classes, functions, adapters,
             tasks, ctors, dtors, lambdas, initialization, entry, embedding,
             module, tls, metadata);
    return w.finish('H');
  }
  static std::string key(const MirProgram &program) {
    BodyKeyWriter writer(program.module(), &program);
    writer.maxBytes = 64 * 1024 * 1024;
    const auto &[foreignStorage, nativeObjectLayout, semanticSnapshot, valid,
                 sourceDebugProfile, target, executionProfile, programKind,
                 failureMetadata, embeddingPlan, programInitialization,
                 hostedStartupPlan, hostedStartupBody, moduleBody,
                 threadLocalStorage, payloadEnums, integralEnums, classes,
                 noAmbientStorageImports, functions, nativeCallbacks,
                 threadTasks, constructors, destructors, lambdas] = program;
    writer.fields('P', foreignStorage, nativeObjectLayout,
                  semanticSnapshot != 0,
                  semanticSnapshot == moduleBody.placeDomain.snapshot, valid,
                  sourceDebugProfile, target, executionProfile, programKind,
                  failureMetadata, embeddingPlan, programInitialization,
                  hostedStartupPlan, hostedStartupBody, moduleBody,
                  threadLocalStorage, payloadEnums, integralEnums, classes,
                  noAmbientStorageImports, functions, nativeCallbacks,
                  threadTasks, constructors, destructors, lambdas);
    return writer.finish('P');
  }
};

std::string stagedSourceKey(const SourceUnit &unit, std::string_view text) {
  if (!unit.tokens || unit.compiledTemplate)
    return {};
  BodyKeyWriter writer;
  writer.maxBytes = 48 * 1024 * 1024;
  writer.fields(unit.path.string(), text, *unit.tokens);
  return writer.finish('U');
}

std::string stagedInputKey(const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SourceGraph &graph,
                           const SemanticModel &model) {
  return StagedProgramIdentity::input(hir, metadata, graph, model);
}
std::string stagedProgramVerificationKey(const MirProgram &program) {
  return StagedProgramIdentity::key(program);
}

bool copiedReferenceCallResult(const MirInstruction &producer,
                               const MirProgram *program) {
  if (!program || !producer.functionTarget || producer.loan ||
      producer.dispatch != CallDispatch::Static ||
      producer.borrowAccess != AccessMode::ReadOnly)
    return false;
  const auto *target = program->findFunctionInstance(*producer.functionTarget);
  return target && producer.info.type == target->returnType &&
         copiedReferenceParameter(*target).has_value();
}

std::string functionBodyVerificationKey(const MirBody &body,
                                        const MirProgram *program) {
  BodyKeyWriter writer(body, program);
  // These optional tables use additional source anchors. Keep their raw
  // identities until their consuming verifiers support the same translation.
  writer.relativeSourceLabels = !body.sourceDebug.tables &&
                                body.rangeIterations.empty() &&
                                body.programConstantSubstitutions.empty();
  writer.fields(structureReceiptTag, writer.relativeSourceLabels, body);
  if (!writer.complete || writer.bytes.size() > writer.maxBytes)
    return {};
  // This is the only callee-body fact the structural pass queries.
  for (const auto &block : body.blocks)
    for (const auto &inst : block.instructions)
      if (inst.kind == MirInstructionKind::Call && inst.functionTarget &&
          inst.borrowOrigin != BorrowOriginKind::None)
        writer.write(copiedReferenceCallResult(inst, program));
  return writer.finish(structureReceiptTag);
}

std::string functionLoanVerificationKey(std::string_view structuralKey,
                                        const MirCarrierFlow &carried) {
  BodyKeyWriter writer;
  writer.fields(loanReceiptTag, structuralKey, carried);
  return writer.finish(loanReceiptTag);
}
} // namespace lang::mir_detail
