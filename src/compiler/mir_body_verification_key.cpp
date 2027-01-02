#include "mir_body_verification_key.h"
#include "gti/diagnostic.h"
#include "gti/source_graph.h"
#include "mir_carrier_flow.h"
#include "mir_function_summary.h"
#include "mir_verification_queries.h"
#include "mir_verification_session.h"
#include "staged_syntax_identity.h"
#include "verified_macro_unit.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/BLAKE3.h>

#include <algorithm>
#include <array>
#include <concepts>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>

namespace lang::mir_detail {
struct FunctionReceiptIdentities {
  using Space = ReceiptSpace;
  struct Index {
    std::unordered_map<std::size_t, std::string> names;
    // Two different IDs with the same anchor must never become equal in
    // the encoded proof, even for generated declarations and specializations.
    std::unordered_map<std::string, std::size_t> owners;

    void add(std::size_t id, std::string name) {
      if (!id || name.empty())
        return;
      auto [entry, first] = names.try_emplace(id, std::move(name));
      if (!first) {
        if (entry->second != name)
          entry->second.clear();
        return;
      }
      auto [prior, unique] = owners.emplace(entry->second, id);
      if (!unique) {
        names.at(prior->second).clear();
        entry->second.clear();
      }
    }
  };
  std::array<Index, static_cast<std::size_t>(Space::Raw)> indices;
  std::size_t snapshot = 0;

  void add(Space kind, std::size_t id, std::string name) {
    indices[static_cast<std::size_t>(kind)].add(id, std::move(name));
  }
  std::string_view find(Space kind, std::size_t id) const {
    const auto &index = indices[static_cast<std::size_t>(kind)].names;
    const auto row = index.find(id);
    return row == index.end() ? std::string_view{}
                              : std::string_view(row->second);
  }
};

namespace {
// Only the producer uses this translation. Stable declaration anchors and
// first-use ordinals preserve sharing and distinguish generated symbols even
// when declarations have the same spelling. No iteration over hash tables
// determines the stream. Instance and local MIR indices already belong to the
// single-root deterministic lowering, independent of the application.
struct ProducerEvidence {
  const SemanticModel &model;
  std::unordered_map<SymbolId, const SymbolRecord *> concrete;
  std::map<ReceiptSpace, std::unordered_map<std::size_t, std::size_t>> numbers;
  std::vector<SourceUnitId> sources;
  llvm::BLAKE3 hash, plan;
  ProducerEvidence(const SemanticModel &model, const HirProgram &hir)
      : model(model) {
    for (const auto &s : hir.instanceSymbols())
      concrete.emplace(s.id, &s);
  }
};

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
                const SemanticModel &model, StagedLocals &locals)
      : placeSnapshot(hir.module().placeDomain.snapshot),
        semanticSnapshot(hir.analysisSeal().programSnapshot), graph(&graph),
        locals(&locals), database(&model.database()) {
    maxBytes = 96 * 1024 * 1024;
    for (const auto &symbol : hir.instanceSymbols())
      instanceSymbols.emplace(symbol.id, symbol.kind);
    for (const auto *stmt : model.analysisSeal().activeStatements)
      canonical.insert(stmt);
  }
  using Space = ReceiptSpace;
  const FunctionReceiptIdentities *identities = nullptr;

  ProducerEvidence *producer = nullptr;
  void flushProducer() {
    producer->hash.update(llvm::ArrayRef(
        reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()));
    bytes.clear();
  }

  void producerName(Space space, std::size_t id) {
    if (!id) {
      write(0u);
      return;
    }
    switch (space) {
    case Space::HostSymbol:
      space = Space::Symbol;
      break;
    case Space::HostFunction:
      space = Space::Function;
      break;
    case Space::HostClass:
      space = Space::Class;
      break;
    case Space::HostEnum:
      space = Space::Enum;
      break;
    case Space::HostSource:
      space = Space::Source;
      break;
    case Space::Source:
    case Space::Symbol:
    case Space::Function:
    case Space::Class:
    case Space::Enum:
    case Space::Site:
    case Space::HostAlias:
    case Space::HostExpansion:
    case Space::HostParameter:
    case Space::HostLambda:
    case Space::HostSelection:
      break;
    default:
      write(id);
      return;
    }
    auto &numbers = producer->numbers[space];
    auto [it, first] = numbers.try_emplace(id, numbers.size() + 1);
    write(it->second);
    if (!first)
      return;

    // The portable identity renumbers these. A detached host plan stores
    // the original symbol and type numbers. Bind each first-use ordinal to
    // its original number, in traversal order (including per-body resets).
    // Other IDs are already exact in the portable stream.
    std::array<uint8_t, 9> binding{};
    binding[0] = static_cast<uint8_t>(space);
    for (unsigned i = 0; i != 8; ++i)
      binding[1 + i] = static_cast<uint8_t>(uint64_t(id) >> (8 * i));
    producer->plan.update(binding);

    const auto &model = producer->model;
    auto declaration = [&](const auto *info) {
      write(info != nullptr);
      if (info) {
        fields(label(Space::Source, info->sourceUnit), info->qualifiedName);
        write(info->declaration != nullptr);
        if (info->declaration)
          write(info->declaration->name().position);
      }
    };
    switch (space) {
    case Space::Source:
      producer->sources.push_back(id);
      break;
    case Space::Function:
      declaration(model.findFunction(id));
      break;
    case Space::Class:
      declaration(model.findClassType(id));
      break;
    case Space::Enum:
      declaration(model.findEnumType(id));
      break;
    case Space::Symbol: {
      auto found = producer->concrete.find(id);
      const auto *s = found == producer->concrete.end()
                          ? model.database().findSymbol(id)
                          : found->second;
      write(s != nullptr);
      if (s)
        fields(label(Space::Source, s->sourceUnit), s->kind, s->name,
               s->qualifiedName, s->nameSpan.start, s->nameSpan.end);
      break;
    }
    default:
      break;
    }
  }

  // The raw and resolved forms have distinct tags. A missing or ambiguous
  // identity retains the old exact-number requirement. Each space has an
  // injective mapping, so aliasing, non-aliasing and zeroes are preserved.
  void identity(Space space, std::size_t id) {
    if (producer) {
      producerName(space, id);
      return;
    }
    if (space >= Space::HostSource) {
      write(id);
      return;
    }
    if (locals && id && space == Space::Symbol) {
      stagedSymbol(id);
      return;
    }
    if (space == Space::Symbol)
      if (const auto local = bodyLocals.find(id); local != bodyLocals.end()) {
        fields(3u, local->second);
        return;
      }
    if ((!identities && bodyLocals.empty()) || !id || space == Space::Raw) {
      write(id);
      return;
    }
    const auto name =
        identities ? identities->find(space, id) : std::string_view{};
    if (name.empty())
      fields(1u, id);
    else
      fields(2u, name);
  }
  template <class T> void identity(Space space, const std::optional<T> &id) {
    write(id.has_value());
    if (id)
      identity(space, *id);
  }
  template <class T> void identity(Space space, const std::vector<T> &ids) {
    write(ids.size());
    for (auto id : ids) {
      if (!complete || bytes.size() > maxBytes) {
        complete = false;
        return;
      }
      identity(space, id);
    }
  }

  // How many bodies were analysed first decides the numbers of a body's own
  // locals. A receipt numbers them by the places of the body.
  std::unordered_map<SymbolId, std::size_t> bodyLocals;
  void numberLocals(const MirBody &body) {
    for (const auto &place : body.places)
      if (place.root == MirPlaceRootKind::Binding && place.binding &&
          place.symbol)
        bodyLocals.emplace(place.symbol, bodyLocals.size());
  }

  void stagedSymbol(SymbolId id) {
    const auto found = instanceSymbols.find(id);
    const auto *record =
        found == instanceSymbols.end() ? database->findSymbol(id) : nullptr;
    const auto kind = found != instanceSymbols.end() ? found->second
                      : record                       ? record->kind
                                                     : SymbolKind::Field;
    const bool function = record && StagedLocals::function(kind);
    if (!function && !StagedLocals::local(kind)) {
      fields(1u, id);
      return;
    }
    const auto [number, first] =
        locals->numbers.emplace(id, locals->symbols.size());
    if (first)
      locals->symbols.push_back(id);
    fields(2u, number->second);
    if (!first)
      return;
    if (function)
      fields(record->sourceUnit, record->nameSpan.start, record->nameSpan.end,
             record->qualifiedName);
    else
      ordered.push_back(number->second);
  }
  // Lowering may compare the numbers of two locals.
  std::vector<std::size_t> ordered;
  void localOrder() {
    auto order = ordered;
    std::ranges::sort(order, {}, [&](auto i) { return locals->symbols[i]; });
    write(order);
  }

  // The staged-program encoder expands the same member lists and translates
  // only local symbols. Only a function receipt uses the per-program index.
  template <class T> struct Labeled {
    Space space;
    const T &value;
  };
  template <class T> void write(const Labeled<T> &item) {
    identity(item.space, item.value);
  }
  template <class T> static Labeled<T> label(Space space, const T &value) {
    return {space, value};
  }
  static Space ownerSpace(MirBodyKind kind) {
    switch (kind) {
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
      return Space::ClassInstance;
    case MirBodyKind::Function:
    case MirBodyKind::HostedStartup:
      return Space::FunctionInstance;
    case MirBodyKind::Constructor:
      return Space::Constructor;
    case MirBodyKind::Destructor:
      return Space::Destructor;
    default:
      return Space::Raw;
    }
  }

  llvm::SmallVector<char, 2048> bytes;
  bool complete = true;
  bool relativeSourceLabels = false;
  bool bindingOnly = false;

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
  void write(const ConstantText &value) {
    if (const auto *text = value.bytes())
      write(*text);
    else
      complete = false;
  }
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
      if (producer && bytes.size() >= 65536)
        flushProducer();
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
  template <typename T> void write(const OptionalPayload<T> &value) {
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
      if ((++depth <= 128 || producer) && bytes.size() <= maxBytes && complete)
        write(*value);
      else
        complete = false;
      --depth;
    }
  }
  void write(const TokenSourceName &value) { write(value.text()); }
  void write(const SemanticTypeList &value) { write(value.items()); }
  void write(const LambdaTypeContext &value) { write(value.arguments()); }
  void write(const UpdateArithmeticDomain &value) { write(value.type()); }

  void write(const FunctionControlContract &value) {
    fields(label(Space::Function, value.declaration()), value.intrinsic(),
           value.neverReturns(), value.tracksCaller());
    // The declaration seal belongs to the semantic program. Some local
    // caller-location checks also compare it with the body's place domain.
    const auto id = value.snapshot();
    if (!semanticSnapshot || id != semanticSnapshot)
      complete = false;
    write(!bindingOnly && id == placeSnapshot);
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
  StagedLocals *locals = nullptr;
  const SemanticDatabase *database = nullptr;
  std::unordered_map<SymbolId, SymbolKind> instanceSymbols;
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
    fields(p.source(), p.function(), p.parameters(), p.published());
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
    fields(label(Space::Body, body), revision);
  }
  // HIR allocates values and statements from two separate program-wide
  // counters. Within a source function their labels identify producers,
  // consumers and expression roots by equality and order. Keep zero distinct
  // and encode the signed distance from the first nonzero label of each kind.
  using LabelSpace = ReceiptSpace;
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
  // Concrete bodies can be analysed with independent selection counters.
  // Preserve aliasing within a body, never across unrelated bodies.
  void beginRecord(const auto &) {}
  void beginRecord(const MirBody &) {
    if (producer)
      producer->numbers.erase(Space::HostSelection);
  }

#define MIR_RECEIPT_FIELDS(Type, ...)                                          \
  void write(const Type &record) {                                             \
    beginRecord(record);                                                       \
    const auto &[__VA_ARGS__] = record;                                        \
    this->fields(__VA_ARGS__);                                                 \
  }

  template <Space kind, typename R, typename T>
  static auto projected(const R &record, const T &value) {
    if constexpr (kind == Space::Value || kind == Space::Statement)
      return SourceLabel{kind, value};
    else if constexpr (kind == Space::Values)
      return SourceValues{value};
    else if constexpr (kind == Space::BodyOwner)
      return label(ownerSpace(record.kind), value);
    else if constexpr (kind == Space::Carrier)
      return label(record.kind == MirPlaceRootKind::Binding  ? Space::Binding
                   : record.kind == MirPlaceRootKind::Symbol ? Space::Symbol
                                                             : Space::Raw,
                   value);
    else if constexpr (kind == Space::ProjectionSelection) {
      // A dynamic subscript carries the same semantic selection in the
      // ownership event, place key and MIR projection. Its number depends
      // on which expressions the caller caused to be analysed first.
      if constexpr (std::same_as<R, PlaceProjection>)
        return label(record.kind == PlaceProjectionKind::DynamicIndex
                         ? Space::HostSelection
                         : Space::Raw,
                     value);
      else {
        if (record.kind == MirProjectionKind::Base)
          return label(Space::ClassInstance, value);
        return label(record.kind == MirProjectionKind::Index &&
                             !record.constantIndex
                         ? Space::HostSelection
                         : Space::Raw,
                     value);
      }
    } else if constexpr (kind == Space::AggregateIdentity)
      return label(record.kind == ConstantAggregateKind::Object ? Space::Class
                   : record.kind == ConstantAggregateKind::PayloadEnum
                       ? Space::Enum
                       : Space::Raw,
                   value);
    else
      return label(kind, value);
  }

// Decompose every record once and select the identity space of each field.
// The archive codec expands the same list to unmodified member names.
#define MIR_PLAIN(space, name) name
#define MIR_PROJECT(space, name) projected<Space::space>(record, name)
#define MIR_LABELED_RECORD(Type, MEMBERS)                                      \
  void write(const Type &record) {                                             \
    const auto &[MEMBERS(MIR_PLAIN)] = record;                                 \
    this->fields(MEMBERS(MIR_PROJECT));                                        \
  }

#include "mir_staged_hir_fields.inc"
#include "mir_structural_fields.inc"
  void write(const MirFunctionInstance &v) {
    write(static_cast<const MirFunctionContract &>(v));
    fields(v.body);
  }
  MIR_RECEIPT_FIELDS(SourceDebugRecord<HirSourceDebugTables>, collection,
                     tables)
  void write(const HirSourceDebugTables &) { complete = false; }
  // Not a fact that a verification reads.
  void write(const MirScopeEnds &) {}
  // Debug source tables carry independently sealed pointer mappings; miss
  // conservatively until they have their own portable identity.
  void write(const BindingDependency &) { complete = false; }
  void write(const AppliedConceptRequirement &) { complete = false; }
#undef MIR_LABELED_RECORD
#undef MIR_PROJECT
#undef MIR_PLAIN
#undef MIR_RECEIPT_FIELDS
};
} // namespace

// Build names once from the same checked HIR that supplies the MIR. Neither
// a cache file nor the library supplies the translation. Workers only read
// the completed index, which is replaced before a different HIR is lowered.
void VerificationSession::prepareFunctionIdentities(
    const HirProgram &hir, const SourceGraph &graph, const SemanticModel &model,
    const FailureMetadata &metadata) {
  identities.reset();
  if (!functionReceiptsEnabled() || !hir.valid())
    return;
  using Space = ReceiptSpace;
  auto names = std::make_shared<FunctionReceiptIdentities>();
  names->snapshot = hir.module().placeDomain.snapshot;
  auto digest = [&](Space kind, const auto &...values) {
    BodyKeyWriter writer;
    writer.identities = names.get();
    writer.fields(kind, values...);
    return writer.finish('I');
  };

  for (const auto &unit : graph.sourceUnits()) {
    std::string name;
    if (unit.prelude)
      name = digest(Space::Source, 0u);
    else if (unit.standardLibraryName)
      name = digest(Space::Source, 1u, *unit.standardLibraryName);
    else if (unit.packageIdentity && unit.packageRelativePath)
      name = digest(Space::Source, 2u, *unit.packageIdentity,
                    *unit.packageRelativePath);
    else
      name = digest(Space::Source, 3u, unit.path.generic_string());
    names->add(Space::Source, unit.id, std::move(name));
  }
  auto unitName = [&](SourceUnitId id) {
    return names->find(Space::Source, id);
  };
  auto declaration = [&](Space kind, const auto *info) {
    if (!info || !info->declaration || !info->id)
      return;
    const auto &token = info->declaration->name();
    const auto source = unitName(info->sourceUnit);
    if (source.empty() || token.generated || token.expansion)
      return;
    names->add(kind, info->id,
               digest(kind, source, info->qualifiedName, token.position,
                      token.lexeme));
  };
  for (const auto &type : hir.classInstances())
    declaration(Space::Class, model.findClassType(type.declaration));
  for (const auto &type : hir.enumDeclarations())
    declaration(Space::Enum, model.findEnumType(type.declaration));
  for (const auto &fn : hir.functionInstances())
    declaration(Space::Function, model.findFunction(fn.declaration));
  auto symbol = [&](const SymbolRecord &s) {
    const auto source = unitName(s.sourceUnit);
    if (!source.empty() && !s.generated && !s.expansion)
      names->add(Space::Symbol, s.id,
                 digest(Space::Symbol, source, s.kind, s.qualifiedName, s.name,
                        s.nameSpan.start, s.nameSpan.end));
  };
  for (const auto &s : model.database().symbols())
    symbol(s);
  for (const auto &s : hir.instanceSymbols())
    symbol(s);
  for (const auto &site : metadata.assignments())
    names->add(Space::Site, site.site,
               digest(Space::Site, unitName(site.sourceUnit), site.start,
                      site.end, site.line, site.outcomes));
  for (const auto &site : metadata.callerAssignments())
    names->add(Space::Site, site.site,
               digest(Space::Site, unitName(site.origin.sourceUnit),
                      site.origin.start, site.origin.end, site.origin.line,
                      metadata.callerOutcomes()));

  // Unused arguments still distinguish two specializations with the same
  // lowered signature. Method owners carry their own type and value arguments.
  for (const auto &type : hir.classInstances()) {
    if (names->find(Space::Class, type.declaration).empty())
      continue;
    names->add(Space::ClassInstance, type.id,
               digest(Space::ClassInstance, type.type, type.typeArguments,
                      type.valueArguments));
  }
  auto owner = [&](HirClassInstanceId id) {
    return names->find(Space::ClassInstance, id);
  };
  for (const auto &fn : hir.functionInstances()) {
    const auto declared = names->find(Space::Function, fn.declaration);
    const auto receiver = owner(fn.owner.value_or(0));
    if (declared.empty() || (fn.owner && receiver.empty()))
      continue;
    names->add(Space::FunctionInstance, fn.id,
               digest(Space::FunctionInstance, declared, receiver,
                      fn.typeArguments, fn.valueArguments, fn.parameterTypes,
                      fn.returnType, fn.staticMember, fn.receiverMutability,
                      fn.requiresUnsafe, fn.neverReturns, fn.tracksCaller));
  }
  for (const auto &ctor : hir.constructorInstances()) {
    const auto receiver = owner(ctor.owner);
    if (receiver.empty() || (!ctor.generatedDefault &&
                             (!ctor.source || ctor.source->name().generated ||
                              ctor.source->name().expansion)))
      continue;
    names->add(Space::Constructor, ctor.id,
               digest(Space::Constructor, receiver, ctor.generatedDefault,
                      ctor.source ? ctor.source->name().position : 0,
                      ctor.typeArguments, ctor.valueArguments,
                      ctor.parameterTypes, ctor.requiresUnsafe));
  }
  for (const auto &dtor : hir.destructorInstances())
    if (auto receiver = owner(dtor.owner); !receiver.empty())
      names->add(Space::Destructor, dtor.id,
                 digest(Space::Destructor, receiver));

  // Carrier flow can refer to *another* function's formal. Qualifying slots
  // by concrete owner preserves that relationship in both receipt stages.
  for (const auto &fn : hir.functionInstances()) {
    const auto name = names->find(Space::FunctionInstance, fn.id);
    if (name.empty())
      continue;
    names->add(Space::Body, fn.body.placeDomain.body, std::string(name));
    std::size_t slot = 0;
    for (const auto &binding : fn.body.bindings)
      names->add(Space::Binding, binding.id,
                 digest(Space::Binding, name, slot++));
  }
  for (auto &index : names->indices)
    decltype(index.owners){}.swap(index.owners);
  identities = std::move(names);
}

const FunctionReceiptIdentities *
VerificationSession::identitiesFor(const MirBody &body) const {
  if (!identities || !identities->snapshot ||
      identities->snapshot != body.placeDomain.snapshot ||
      identities->find(ReceiptSpace::Body, body.placeDomain.body).empty())
    return nullptr;
  return identities.get();
}

// Both projections decompose private fields exhaustively. The archived HIR
// input retains absolute IDs for rebinding. The independent host producer
// instead names declarations and renumbers external references.
struct StagedProgramIdentity {
  static void seal(VerifiedMacroUnit &unit, const HirProgram &hir,
                   const SourceGraph &graph, const SemanticModel &model) {
    const auto &program = unit.mir;
    ProducerEvidence evidence(model, hir);
    BodyKeyWriter w(program.module(), &program);
    w.producer = &evidence;
    w.maxBytes = std::numeric_limits<std::size_t>::max();
    using Space = ReceiptSpace;
    // Decompose all program fields, as for the authenticated archive.
    // The snapshot and global source table include the unfinished caller.
    // Normalize their references, never hash the entire application.
    const auto &[foreignStorage, nativeObjectLayout, semanticSnapshot, valid,
                 nativeBorrowProofRequired, stagedForNativeCheck,
                 incompleteBodies, sourceDebugProfile, target, executionProfile,
                 programKind, failureMetadata, embeddingPlan,
                 programInitialization, textStaticSymbols, pendingImmutableData,
                 hostedStartupPlan, hostedStartupBody, moduleBody,
                 threadLocalStorage, payloadEnums, integralEnums, classes,
                 classesByType, unionMembers, noAmbientStorageImports,
                 failureFreeImports, checkedPackageDefinitions,
                 omitsApplicationDefinitions, omitsThreadStart,
                 hiddenImplementations, assumedPointerTargets, omittedStatics,
                 packageRetentions, packageConstructors, regionRelations,
                 packageDestructors, packageLambdas, lifecycleStorage,
                 functions, nativeCallbacks, threadTasks, constructors,
                 destructors, lambdas] = program;
    // Derived lookup indexes, like the archive's.
    static_cast<void>(classesByType);
    static_cast<void>(unionMembers);
    // As for the archive, a unit never stands for a partial application:
    // its verification must not rest on assumptions about omitted code.
    // Staging binds no package definition either, so there is none to name.
    if (omitsApplicationDefinitions || omitsThreadStart ||
        hiddenImplementations != HirProgram::HiddenImplementations{} ||
        !assumedPointerTargets.empty() || !omittedStatics.empty() ||
        !checkedPackageDefinitions.empty() || !packageRetentions.empty() ||
        !packageConstructors.empty() || !packageDestructors.empty() ||
        !packageLambdas.empty() || !lifecycleStorage.empty() ||
        !failureFreeImports.empty() || !incompleteBodies.empty())
      throw std::logic_error("Incomplete verified macro identity");

    // The program-wide native layout flag is not part of the identity: it can
    // come from the caller, and the code does not depend on it. The layouts
    // that the code does depend on are named one by one below.
    static_cast<void>(nativeObjectLayout);
    // Another checker judged such a unit, and its MIR can differ.
    if (nativeBorrowProofRequired)
      w.fields(std::string_view("native-borrow-proof"), stagedForNativeCheck);
    w.fields(unit.profile, unit.host, unit.root, unit.input, unit.types, target,
             executionProfile, programKind, sourceDebugProfile, foreignStorage,
             embeddingPlan, programInitialization,
             w.label(Space::Symbol, textStaticSymbols), hostedStartupPlan,
             hostedStartupBody, moduleBody, threadLocalStorage, payloadEnums,
             integralEnums, classes, noAmbientStorageImports, functions,
             nativeCallbacks, threadTasks, constructors, destructors, lambdas);
    // A scalar import may carry a row. No code depends on it, so it is named
    // and never refused.
    w.fields(regionRelations.size());
    for (const auto &[body, row] : regionRelations) {
      w.fields(body.first, body.second, row.determined, row.positions,
               row.pairs.size());
      for (const auto &[longer, shorter] : row.pairs)
        w.fields(longer, shorter);
    }
    w.fields(failureMetadata.assignments().size());
    for (const auto &a : failureMetadata.assignments())
      w.fields(w.label(Space::Source, a.sourceUnit), a.start, a.end, a.line,
               a.outcomes, w.label(Space::Site, a.site));
    w.fields(failureMetadata.callerAssignments().size());
    for (const auto &a : failureMetadata.callerAssignments())
      w.fields(a.origin, w.label(Space::Site, a.site));
    w.fields(failureMetadata.callerOutcomes(), unit.layouts.size());
    for (const auto &fact : unit.layouts) {
      w.fields(fact.type, fact.native, fact.object.has_value());
      if (fact.object)
        w.fields(fact.object->size, fact.object->alignment, fact.object->valid);
    }
    w.write(unit.origins.size());
    for (const auto &origin : unit.origins) {
      const auto &t = origin.token;
      w.fields(origin.value, t.source, t.position, t.line, t.kind,
               t.sourceLength, t.lexeme, t.generated,
               w.label(Space::HostExpansion, t.expansion));
      if (w.bytes.size() >= 65536)
        w.flushProducer();
    }
    // Keep the resolution of the producing modules and selected
    // configuration. Unrelated application bodies, caller syntax and
    // whole-file source digests are deliberately absent.
    w.write(evidence.sources.size());
    for (const auto id : evidence.sources) {
      const auto *s = graph.findUnit(id);
      w.write(s != nullptr);
      if (!s)
        continue;
      auto &dependency = unit.sources.emplace_back(
          VerifiedMacroUnit::Dependency{id,
                                        s->path.generic_string(),
                                        s->packageIdentity,
                                        s->packageRelativePath,
                                        graph.isCompilerTrusted(id),
                                        {}});
      w.fields(dependency.path, s->role, dependency.package,
               dependency.relativePath, s->standardLibraryName,
               dependency.compilerTrusted, s->inactiveSpans);
      for (const auto &edge : graph.dependencyEdges()) {
        if (edge.source != id)
          continue;
        const auto *targetUnit = graph.findUnit(edge.target);
        if (targetUnit) {
          dependency.imports.push_back(targetUnit->path.generic_string());
          w.fields(true, edge.kind, edge.includeSpelling,
                   dependency.imports.back(), targetUnit->packageIdentity,
                   targetUnit->packageRelativePath);
        }
      }
      w.write(false);
    }
    if (!w.complete)
      throw std::logic_error("Incomplete verified macro identity");
    w.flushProducer();
    static constexpr char digits[] = "0123456789abcdef";
    const auto append = [&](std::string &out, const auto &digest) {
      for (auto byte : digest) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 15]);
      }
    };
    const auto producer = evidence.hash.final();
    append(unit.identity, producer);
    evidence.plan.update(producer);
    append(unit.planBinding, evidence.plan.final());
  }

  static std::string input(const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SourceGraph &graph, const SemanticModel &model,
                           StagedLocals &locals) {
    BodyKeyWriter w(hir, graph, model, locals);
    const auto &[FOREIGN, owners, native, valid, debug, execution, kind, seal,
                 enums, symbols, classes, classesByType, packageEntries,
                 packageConstructors, packageDestructors, packageLambdas,
                 lambdaChecks, hidden, pointers, statics, functions, adapters,
                 tasks, ctors, dtors, lambdas, initialization, entry, embedding,
                 module, tls, sourceValues] = hir;
    // Staged programs have no linker or local package receipts, and no
    // previous application build.
    if (!packageEntries.empty() || !packageConstructors.empty() ||
        !packageDestructors.empty() || !packageLambdas.empty() ||
        hidden != HirProgram::HiddenImplementations{} || !pointers.empty() ||
        !statics.empty())
      return {};
    static_cast<void>(classesByType);
    static_cast<void>(lambdaChecks);
    // owners simply keep source nodes alive. The identity includes every
    // referenced node. The auxiliary lookup indices are not an input to
    // MIR construction. The analysis seal supplies target and source trust.
    w.fields(std::string_view("staged-hir-range-owners-v2"), FOREIGN, native,
             valid, debug, execution, kind, seal.target, seal.sourceGraph,
             enums, symbols, classes, functions, adapters, tasks, ctors, dtors,
             lambdas, initialization, entry, embedding, module, tls, metadata);
    w.localOrder();
    return w.finish('H');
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

// Keep every signature, delimiter, helper and parser input. Only the
// interior of a different procedural body can be dropped. Each segment
// owns its exact spelling and relative token positions. Its absolute base
// is reconstructed from the live declaration boundaries on a proof hit.
// Parse recovery, projected syntax and incomplete lexical evidence fall
// back to the same whole-source digest used for ordinary imports.
void stagedMacroDefinitions(SourceUnit &unit, std::string_view text,
                            const std::vector<Token> &tokens,
                            const StmtList &declarations) {
  const auto path = unit.path.string();
  BodyKeyWriter outline;
  outline.fields(path);
  auto bodies = std::make_shared<SourceUnit::MacroDefinitions>();
  std::size_t cursor = 0, index = 0, omitted = 0;
  int baseLine = 0;
  auto emit = [&](BodyKeyWriter &writer, std::size_t end, bool last = false) {
    writer.fields(text.substr(cursor, end - cursor));
    while (index < tokens.size() && (last || tokens[index].position < end)) {
      Token token = tokens[index++];
      if (token.position < cursor || token.line < baseLine)
        return false;
      token.position -= cursor;
      token.line -= baseLine;
      writer.fields(true, token);
    }
    writer.fields(false);
    cursor = end;
    if (index)
      baseLine = tokens[index - 1].line;
    return true;
  };
  for (const auto &token : tokens)
    if (token.generated || token.expansion || token.completion ||
        token.source != path || token.position > text.size())
      return;
  // Keep lexical order through nested and reopened namespaces. The
  // namespace declarations and all their export markers remain in the
  // shared segments; only disjoint procedure interiors are separated.
  const auto collect = [&](auto &visit, const StmtList &group) -> bool {
    for (const auto &item : group) {
      if (const auto *space = stmtAs<NamespaceDecl>(item.get())) {
        if (!visit(visit, space->declarations()))
          return false;
        continue;
      }
      const auto *fn = stmtAs<FunctionDecl>(item.get());
      if (!fn || !fn->isProceduralMacro() || !fn->body() ||
          !fn->body()->extent())
        continue;
      const auto &span = *fn->body()->extent();
      const auto at = fn->name().position;
      if (span.source != path || fn->name().source != path || at < cursor ||
          span.start <= at || span.end > text.size() ||
          span.end <= span.start + 1 || text[span.start] != '{' ||
          text[span.end - 1] != '}')
        return false;
      if (!emit(outline, span.start + 1) || !index ||
          tokens[index - 1].kind != TokenKind::LEFT_BRACE ||
          tokens[index - 1].position != span.start)
        return false;
      BodyKeyWriter body;
      const int firstLine = baseLine;
      if (!emit(body, span.end - 1) || index == tokens.size() ||
          tokens[index].line < firstLine ||
          tokens[index].kind != TokenKind::RIGHT_BRACE ||
          tokens[index].position != span.end - 1)
        return false;
      // The next segment starts at the closing brace, including when the
      // previous body ends with comments or whitespace on several lines.
      baseLine = tokens[index].line;
      SourceUnit::MacroDefinition row{body.finish('B'), at - omitted,
                                      span.start + 1, span.end - 1,
                                      baseLine - firstLine};
      outline.fields(row.name, row.begin - omitted);
      omitted += row.end - row.begin;
      if (row.key.empty() || !bodies->emplace(at, std::move(row)).second)
        return false;
    }
    return true;
  };
  if (!collect(collect, declarations))
    return;
  if (bodies->size() < 2 || !emit(outline, text.size(), true))
    return;
  const auto shared = outline.finish('D');
  if (shared.empty())
    return;
  for (auto &[_, row] : *bodies)
    row.key += shared;
  unit.stagedMacroDefinitions = std::move(bodies);
}

std::string stagedInputKey(const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SourceGraph &graph, const SemanticModel &model,
                           StagedLocals &locals) {
  return StagedProgramIdentity::input(hir, metadata, graph, model, locals);
}

std::string functionSummaryKey(const MirFunctionSummary &summary) {
  BodyKeyWriter writer;
  // Ordered lists (parameters, paths, ABI) retain order. Effect sets and
  // closure results can arrive in any traversal order, including in an SCC.
  auto canonical = [](auto values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return values;
  };
  // Never mint an identity for uncomputed retaining obligations.
  if (!summary.retention)
    return {};
  const auto &retention = *summary.retention;
  writer.fields(std::string_view("mir-function-summary-v1"), summary.contract,
                summary.copiedReferenceParameter,
                summary.ownedContents.receiver,
                canonical(summary.ownedContents.parameters), retention.complete,
                retention.formals, retention.returnedOrigins.has_value());
  if (retention.returnedOrigins)
    writer.fields(canonical(*retention.returnedOrigins));
  const auto transfers = canonical(retention.effects);
  writer.fields(transfers.size());
  for (const auto &effect : transfers)
    writer.fields(effect.destination, effect.source);
  std::vector<std::string> accesses;
  for (const auto &access : summary.storage.accesses) {
    BodyKeyWriter row;
    row.fields(access.symbol, access.projections, access.access,
               access.destructiveTransfer);
    auto key = row.finish('a');
    if (key.empty())
      return {};
    accesses.push_back(std::move(key));
  }
  writer.fields(summary.storage.unknown, canonical(std::move(accesses)));
  return writer.finish('F');
}

bool copiedReferenceCallResult(const MirInstruction &producer,
                               const MirProgram *program) {
  if (!program || !producer.functionTarget || producer.loan ||
      producer.dispatch != CallDispatch::Static ||
      producer.borrowAccess != AccessMode::ReadOnly)
    return false;
  const auto *target = program->findFunctionInstance(*producer.functionTarget);
  return target && producer.info.type == target->returnType &&
         MirFunctionSummary::copiedParameter(*target).has_value();
}

std::string
functionBodyVerificationKey(const MirBody &body, const MirProgram *program,
                            const FunctionReceiptIdentities *identities) {
  BodyKeyWriter writer(body, program);
  writer.identities = identities;
  writer.numberLocals(body);
  // These optional tables use additional source anchors. Keep their raw
  // identities until their consuming verifiers support the same translation.
  writer.relativeSourceLabels = !body.sourceDebug.tables &&
                                body.rangeIterations.empty() &&
                                body.programConstantSubstitutions.empty();
  writer.fields(structureReceiptTag, identities != nullptr,
                writer.relativeSourceLabels, body);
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

std::string functionBodyBindingKey(const MirBody &body,
                                   const MirProgram &program) {
  BodyKeyWriter writer(body, &program);
  writer.bindingOnly = true;
  writer.fields(body);
  return writer.finish('B');
}

bool immutableStaticLoan(const MirBody &body, MirLoanId id,
                         const MirProgram *program) {
  const auto *loan = body.findLoan(id);
  const auto *source = loan ? body.findPlace(loan->source) : nullptr;
  return source && source->root == MirPlaceRootKind::Symbol &&
         !source->capture && !source->foreignStorage &&
         source->projections.empty() &&
         source->access == AccessMode::ReadOnly &&
         mirPlainSharedDependency(loan) &&
         loan->additionalDependencies.empty() && program &&
         program->immutableStaticData(source->symbol);
}

bool isStaticTextSymbol(const MirProgram *program, SymbolId symbol) {
  return program && (std::ranges::find(program->textStaticSymbols(), symbol) !=
                         program->textStaticSymbols().end() ||
                     mirStaticTextStorage(*program, symbol));
}

std::string
functionLoanVerificationKey(std::string_view structuralKey, const MirBody &body,
                            const MirProgram *program,
                            const MirCarrierFlow &carried,
                            const FunctionReceiptIdentities *identities) {
  BodyKeyWriter writer;
  writer.identities = identities;
  writer.numberLocals(body);
  writer.fields(std::string_view("mir-loan-query-inputs-v2"), structuralKey,
                carried);
  if (!writer.complete)
    return {};
  // Carrier analysis and the loan state machine consult different facts.
  // Revalidate only the immutable sources, cleanup recipes and storage
  // targets that this body can ask about, including negative answers.
  for (const auto &loan : body.loans)
    writer.write(immutableStaticLoan(body, loan.id, program));
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions)
      if (instruction.kind == MirInstructionKind::Drop ||
          instruction.kind == MirInstructionKind::CleanupBeforeAssign)
        writer.write(mirCleanupObservesContents(program, body, instruction));
  for (const auto &[instruction, stores] : carried.storeInputsByTarget)
    for (const auto &[target, held] : stores)
      if (target.kind == MirPlaceRootKind::Symbol && held && !held->empty())
        writer.write(isStaticTextSymbol(program, target.identity));
  // The members of a union are one storage: paths that part there overlap.
  for (const auto &place : body.places)
    for (const auto &part : place.projections)
      if (part.kind == MirProjectionKind::Field)
        writer.write(!program || program->unionMembers().contains(part.field));
  // Whether a returned value may carry borrows its type does not name.
  writer.write(program && opaqueBorrowResult(*program, body.returnType));
  return writer.finish(loanReceiptTag);
}
} // namespace lang::mir_detail

void lang::VerifiedMacroUnit::sealIdentity(const HirProgram &hir,
                                           const SourceGraph &graph,
                                           const SemanticModel &model) {
  mir_detail::StagedProgramIdentity::seal(*this, hir, graph, model);
}
