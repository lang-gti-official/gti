#include "mir_staged_program_codec.h"
#include "gti/staged_dependency_cache.h"
#include "mir_carrier_flow.h"
#include "staged_closure_journal.h"
#include "staged_dependency_results.h"
#include <llvm/ADT/ArrayRef.h>
#include <llvm/Support/SHA256.h>

#include <array>
#include <limits>
#include <type_traits>

namespace lang::mir_detail {
namespace {
// All values use an explicit wire representation. The serialized program has
// no host addresses, ABI padding, current invocation syntax or cache-owned
// authority. Limit input-driven allocation as well as encoded size.
constexpr size_t limit = 64 * 1024 * 1024;
constexpr std::string_view format = "GTI-STAGED-MIR-5\n";
struct BadArchive {};
enum class Shape {
  Record,
  Vector,
  Optional,
  Payload,
  Unique,
  Shared,
  Variant,
  Set,
  Array
};
template <class T> struct ArchiveType {
  static constexpr auto kind = Shape::Record;
};
#define CONTAINER(Type, Id)                                                    \
  template <class... A> struct ArchiveType<Type<A...>> {                       \
    static constexpr auto kind = Shape::Id;                                    \
  };
CONTAINER(std::vector, Vector)
CONTAINER(std::optional, Optional)
CONTAINER(OptionalPayload, Payload)
CONTAINER(std::unique_ptr, Unique)
CONTAINER(std::shared_ptr, Shared)
CONTAINER(std::variant, Variant)
CONTAINER(std::unordered_set, Set)
#undef CONTAINER
template <class T, std::size_t N> struct ArchiveType<std::array<T, N>> {
  static constexpr auto kind = Shape::Array;
};

template <bool Read> class Archive {
public:
  std::string output;
  std::string_view input;
  std::uint64_t snapshot = 0, placeSnapshot = 0;
  const SemanticModel *model = nullptr;
  const StagedLocals *locals = nullptr;
  std::size_t budget = 320 * 1024 * 1024;
  unsigned depth = 0;

  // Expansion tokens and their corresponding origin spans repeatedly name
  // the same few sources. Keep the names local to this expansion. Overflow
  // is literal, and copied origins still pay the full allocation charge.
  struct Sources {
    std::array<TokenSourceName, 8> names;
    std::size_t count = 0;
  };
  Sources *sources = nullptr;
  std::size_t writeLimit = limit;
  void writeSource(const std::string &name) {
    for (std::size_t i = 0; i < sources->count; ++i)
      if (sources->names[i].text() == name) {
        number(i + 1);
        return;
      }
    number(0);
    field(name);
    if (sources->count < sources->names.size())
      sources->names[sources->count++] = TokenSourceName(name);
  }
  TokenSourceName readSource() {
    const auto index = number();
    if (index > sources->count)
      throw BadArchive{};
    if (index)
      return sources->names[index - 1];
    std::string name;
    field(name);
    TokenSourceName source(std::move(name));
    if (sources->count < sources->names.size())
      sources->names[sources->count++] = source;
    return source;
  }

  TokenSourceName lastSource;
  template <class... T> void fields(T &&...values) { (field(values), ...); }
  // A symbol, with its number in `locals` if it is one of them.
  template <class V> struct Symbols {
    V &value;
  };
  template <class V> void field(Symbols<V> symbols) {
    using T = std::remove_cv_t<V>;
    auto &value = symbols.value;
    if (!locals)
      field(value);
    else if constexpr (ArchiveType<T>::kind == Shape::Vector) {
      if constexpr (Read) {
        auto len = number();
        if (len > input.size())
          throw BadArchive{};
        charge(len, sizeof(SymbolId));
        value.resize(len);
      } else
        number(value.size());
      for (auto &item : value)
        field(Symbols<std::remove_reference_t<decltype(item)>>{item});
    } else if constexpr (Read) {
      const auto n = number();
      if (n % 2 && n / 2 >= locals->symbols.size())
        throw BadArchive{};
      value = n % 2 ? locals->symbols[n / 2] : n / 2;
    } else {
      const auto found = locals->numbers.find(value);
      const auto *record = model->database().findSymbol(value);
      const auto local = [](SymbolKind kind) {
        return kind == SymbolKind::LocalVariable ||
               kind == SymbolKind::Parameter ||
               kind == SymbolKind::LambdaCapture;
      };
      if (found == locals->numbers.end() && value &&
          (!record || local(record->kind)))
        throw BadArchive{};
      number(found == locals->numbers.end() ? 2 * value
                                            : 2 * found->second + 1);
    }
  }
  void charge(std::size_t count, std::size_t width) {
    if (width && count > budget / width)
      throw BadArchive{};
    budget -= count * width;
  }
  std::uint64_t number(std::uint64_t value = 0) {
    if constexpr (Read) {
      std::uint64_t result = 0;
      for (unsigned shift = 0; shift <= 63; shift += 7) {
        if (input.empty())
          throw BadArchive{};
        auto byte = static_cast<std::uint8_t>(input.front());
        input.remove_prefix(1);
        if (shift == 63 && byte > 1)
          throw BadArchive{};
        result |= std::uint64_t(byte & 127) << shift;
        if (byte < 128)
          return result;
      }
      throw BadArchive{};
    } else {
      while (value >= 128) {
        if (output.size() >= writeLimit)
          throw BadArchive{};
        output.push_back(static_cast<char>((value & 127) | 128));
        value >>= 7;
      }
      if (output.size() >= writeLimit)
        throw BadArchive{};
      output.push_back(static_cast<char>(value));
      return 0;
    }
  }
  template <class T> void integer(T &value) {
    using Unsigned = std::make_unsigned_t<std::remove_cv_t<T>>;
    if constexpr (Read) {
      auto n = number();
      if (n > std::numeric_limits<Unsigned>::max())
        throw BadArchive{};
      value = static_cast<T>(static_cast<Unsigned>(n));
    } else
      number(static_cast<Unsigned>(value));
  }
  template <class V, std::size_t I = 0>
  void readVariant(V &value, size_t index) {
    if constexpr (I == std::variant_size_v<V>)
      throw BadArchive{};
    else if (I == index)
      field(value.template emplace<I>());
    else
      readVariant<V, I + 1>(value, index);
  }
  template <class V> void field(V &value) {
    using T = std::remove_cv_t<V>;
    constexpr auto kind = ArchiveType<T>::kind;
    if constexpr (std::same_as<T, bool>) {
      if constexpr (Read) {
        auto n = number();
        if (n > 1)
          throw BadArchive{};
        value = n != 0;
      } else
        number(value);
    } else if constexpr (std::integral<T>)
      integer(value);
    else if constexpr (std::is_enum_v<T>) {
      std::underlying_type_t<T> n{};
      if constexpr (!Read)
        n = static_cast<std::underlying_type_t<T>>(value);
      integer(n);
      if constexpr (Read)
        value = static_cast<T>(n);
    } else if constexpr (std::same_as<T, std::string> ||
                         (!Read && std::same_as<T, std::string_view>)) {
      if constexpr (Read) {
        auto len = number();
        if (len > input.size())
          throw BadArchive{};
        charge(len, 1);
        value.assign(input.substr(0, len));
        input.remove_prefix(len);
      } else {
        number(value.size());
        if (value.size() > writeLimit - output.size())
          throw BadArchive{};
        output.append(value);
      }
    } else if constexpr (std::same_as<T, ConstantText>) {
      // Retain the original counted-string wire representation. The shared
      // backing is local to this decode, never an on-disk identity.
      if constexpr (Read) {
        charge(1, sizeof(std::string));
        std::string bytes;
        field(bytes);
        value = ConstantText(std::move(bytes));
      } else {
        const auto *bytes = value.bytes();
        if (!bytes)
          throw BadArchive{};
        field(*bytes);
      }
    } else if constexpr (std::same_as<T, std::monostate> ||
                         std::same_as<T, std::nullptr_t> ||
                         std::same_as<T, NullConstant>) {
    } else if constexpr (std::same_as<T, TokenSourceName>) {
      if (sources) {
        if constexpr (Read)
          value = readSource();
        else
          writeSource(value.text());
        return;
      }
      // A run of tokens commonly shares a long package source path.
      // Preserve that sharing on disk and when decoding the token stream.
      if constexpr (Read) {
        const auto changed = number();
        if (changed > 1)
          throw BadArchive{};
        if (changed) {
          std::string name;
          field(name);
          lastSource = TokenSourceName(std::move(name));
        }
        value = lastSource;
      } else if (value == lastSource)
        number(0);
      else {
        number(1);
        field(value.text());
        lastSource = value;
      }
    } else if constexpr (std::same_as<T, SourceSpan>) {
      if (!sources)
        return record(value);
      auto &[source, start, end, line] = value;
      if constexpr (Read) {
        const auto name = readSource();
        charge(name.text().size(), 1);
        source = name.text();
      } else
        writeSource(source);
      fields(start, end, line);
    } else if constexpr (std::same_as<T, LambdaTypeContext>) {
      if constexpr (Read) {
        LambdaEnclosingArguments a;
        field(a);
        value = LambdaTypeContext(std::move(a));
      } else
        field(value.arguments());
    } else if constexpr (std::same_as<T, UpdateArithmeticDomain>) {
      if constexpr (Read) {
        SemanticType t;
        field(t);
        value = UpdateArithmeticDomain::from(std::move(t));
      } else
        field(value.type());
    } else if constexpr (std::same_as<T, SemanticTypeList>) {
      if constexpr (Read) {
        SemanticTypeList::Items items;
        field(items);
        value = std::move(items);
      } else
        field(value.items());
    } else if constexpr (std::same_as<T, PlaceDomain>) {
      auto &[domain, body, revision] = value;
      bool exists = domain != 0;
      if constexpr (!Read)
        if (exists && domain != placeSnapshot)
          throw BadArchive{};
      fields(exists, body, revision);
      if constexpr (Read)
        domain = exists ? placeSnapshot : 0;
    } else if constexpr (std::same_as<T,
                                      std::optional<FunctionControlContract>>) {
      bool exists = value.has_value();
      field(exists);
      if (!exists) {
        if constexpr (Read)
          value.reset();
        return;
      }
      if constexpr (Read) {
        FunctionId id{};
        IntrinsicKind intrinsic{};
        bool never{}, tracked{};
        fields(id, intrinsic, never, tracked);
        auto contract = model->functionControlContract(id);
        if (!contract || contract->snapshot() != snapshot ||
            contract->intrinsic() != intrinsic ||
            contract->neverReturns() != never ||
            contract->tracksCaller() != tracked)
          throw BadArchive{};
        value = std::move(contract);
      } else {
        if (value->snapshot() != snapshot)
          throw BadArchive{};
        auto id = value->declaration();
        auto intrinsic = value->intrinsic();
        bool never = value->neverReturns(), tracked = value->tracksCaller();
        fields(id, intrinsic, never, tracked);
      }
    } else if constexpr (kind == Shape::Vector) {
      if constexpr (Read) {
        auto len = number();
        if (len > input.size() + 1)
          throw BadArchive{};
        charge(len, sizeof(typename T::value_type));
        value.resize(len);
      } else
        number(value.size());
      if constexpr (std::same_as<typename T::value_type, bool>) {
        for (size_t i = 0; i < value.size(); ++i) {
          bool b = value[i];
          field(b);
          if constexpr (Read)
            value[i] = b;
        }
      } else
        for (auto &item : value)
          field(item);
    } else if constexpr (kind == Shape::Optional || kind == Shape::Payload ||
                         kind == Shape::Unique || kind == Shape::Shared) {
      bool exists = bool(value);
      field(exists);
      if (!exists) {
        if constexpr (Read)
          value.reset();
        return;
      }
      // Bound recursive source types, constant aggregates and shared graphs.
      if (++depth > 160)
        throw BadArchive{};
      using Element = std::remove_cvref_t<decltype(*value)>;
      if constexpr (Read) {
        charge(1, sizeof(Element));
        Element item{};
        field(item);
        if constexpr (kind == Shape::Optional || kind == Shape::Payload)
          value = std::move(item);
        else if constexpr (kind == Shape::Unique)
          value = std::make_unique<Element>(std::move(item));
        else
          value = std::make_shared<Element>(std::move(item));
      } else
        field(*value);
      --depth;
    } else if constexpr (kind == Shape::Variant) {
      if constexpr (Read)
        readVariant(value, number());
      else {
        number(value.index());
        std::visit([&](auto &item) { field(item); }, value);
      }
    } else if constexpr (kind == Shape::Set) {
      if constexpr (Read) {
        auto len = number();
        if (len > input.size())
          throw BadArchive{};
        charge(len, 32);
        for (size_t i = 0; i < len; ++i) {
          typename T::value_type item{};
          field(item);
          if (!value.insert(item).second)
            throw BadArchive{};
        }
      } else {
        std::vector<typename T::value_type> sorted(value.begin(), value.end());
        std::sort(sorted.begin(), sorted.end());
        field(sorted);
      }
    } else if constexpr (kind == Shape::Array) {
      for (auto &item : value)
        field(item);
    } else
      record(value);
  }

#define MIR_PLAIN(space, name) name
#define MIR_RECEIPT_FIELDS(Type, ...)                                          \
  template <class V>                                                           \
    requires std::same_as<std::remove_cv_t<V>, Type>                           \
  void record(V &v) {                                                          \
    auto &[__VA_ARGS__] = v;                                                   \
    this->fields(__VA_ARGS__);                                                 \
  }
  template <ReceiptSpace space, class V>
  static decltype(auto) labeled(V &value) {
    if constexpr (space == ReceiptSpace::Symbol)
      return Symbols<V>{value};
    else
      return (value);
  }
#define MIR_LABEL(space, name) labeled<ReceiptSpace::space>(name)
#define MIR_LABELED_RECORD(Type, Members)                                      \
  template <class V>                                                           \
    requires std::same_as<std::remove_cv_t<V>, Type>                           \
  void record(V &v) {                                                          \
    auto &[Members(MIR_PLAIN)] = v;                                            \
    this->fields(Members(MIR_LABEL));                                          \
  }
#include "mir_structural_fields.inc"
  template <class V>
    requires std::same_as<std::remove_cv_t<V>, MirFunctionInstance>
  void record(V &v) {
    using Base =
        std::conditional_t<std::is_const_v<V>, const MirFunctionContract,
                           MirFunctionContract>;
    record(static_cast<Base &>(v));
    fields(v.body);
  }
  MIR_RECEIPT_FIELDS(SyntaxCapture, tokens, text, start, origins, textRanges)
  MIR_RECEIPT_FIELDS(SyntaxBudget, nodes, bytes, tokens)
  MIR_RECEIPT_FIELDS(MacroObservation, package, path, kind, digest,
                     contentSha256)
  MIR_RECEIPT_FIELDS(StagedExpansion, syntax, caller, definition, fresh,
                     storage, steps, nativeObjectLayout, source, start, line,
                     observations)
  MIR_RECEIPT_FIELDS(StagedConstantAnswer, value, bindings, steps, depth,
                     nativeObjectLayout)
  template <class V>
    requires std::same_as<std::remove_cv_t<V>, std::pair<size_t, size_t>>
  void record(V &v) {
    fields(v.first, v.second);
  }
#undef MIR_LABELED_RECORD
#undef MIR_LABEL
#undef MIR_RECEIPT_FIELDS
#undef MIR_PLAIN
};
} // namespace
template <class Program, class A>
void StagedProgramCodec::contents(Program &program, A &archive) {
  // Construction of the current HIR seals the snapshot, target and failure
  // table. Every remaining interpreter or verification input is in the wire
  // schema; adding a MIR field breaks this structured binding.
  auto &[foreignStorage, nativeObjectLayout, semanticSnapshot, valid,
         incompleteBodies, sourceDebugProfile, target, executionProfile,
         programKind, failureMetadata, embeddingPlan, programInitialization,
         textStaticSymbols, pendingImmutableData, hostedStartupPlan,
         hostedStartupBody, moduleBody, threadLocalStorage, payloadEnums,
         integralEnums, classes, classesByType, noAmbientStorageImports,
         checkedPackageDefinitions, omitsApplicationDefinitions,
         hiddenImplementations, assumedPointerTargets, packageRetentions,
         packageConstructors, regionRelations, packageDestructors, functions,
         nativeCallbacks, threadTasks, constructors, destructors, lambdas] =
      program;
  static_cast<void>(classesByType);
  // Neither provisional HIR facts nor a body that lacks a part of its source
  // is part of a staged program.
  if (!pendingImmutableData.empty() || !incompleteBodies.empty())
    throw BadArchive{};
  // A staged payload must never confer checked package provenance or
  // stand for a partial application.
  if (!checkedPackageDefinitions.empty() || omitsApplicationDefinitions ||
      !hiddenImplementations.empty() || !assumedPointerTargets.empty() ||
      !packageRetentions.empty() || !packageConstructors.empty() ||
      !regionRelations.empty() || !packageDestructors.empty())
    throw BadArchive{};
  archive.fields(foreignStorage, nativeObjectLayout, valid, sourceDebugProfile,
                 executionProfile, programKind, embeddingPlan,
                 programInitialization, textStaticSymbols, hostedStartupPlan,
                 hostedStartupBody, moduleBody, threadLocalStorage,
                 payloadEnums, integralEnums, classes, noAmbientStorageImports,
                 functions, nativeCallbacks, threadTasks, constructors,
                 destructors, lambdas);
}

namespace {
template <class A>
void invocationFields(A &archive, MacroInvocation &invocation) {
  archive.fields(invocation.key, invocation.locals.symbols,
                 invocation.placeSnapshot, invocation.root, invocation.steps,
                 invocation.nativeLayout);
}
} // namespace

std::string StagedProgramCodec::reference(MacroInvocation &invocation) {
  if (invocation.key.empty())
    return {};
  try {
    Archive<false> out;
    invocationFields(out, invocation);
    return std::move(out.output);
  } catch (const BadArchive &) {
    return {};
  }
}
std::optional<MacroInvocation>
StagedProgramCodec::invocation(std::string_view bytes) {
  try {
    Archive<true> in;
    in.input = bytes;
    MacroInvocation result;
    invocationFields(in, result);
    if (!in.input.empty() || result.key.empty())
      return {};
    return result;
  } catch (const BadArchive &) {
    return {};
  }
}
std::optional<MirProgram>
StagedProgramCodec::restore(std::string_view bytes, const SemanticModel &model,
                            const StagedLocals &locals,
                            std::uint64_t placeSnapshot,
                            std::size_t *decodedBytes) {
  if (bytes.size() > limit || !bytes.starts_with(format))
    return {};
  try {
    MirProgram program;
    Archive<true> archive;
    const auto initialBudget = archive.budget;
    archive.model = &model;
    archive.locals = &locals;
    archive.snapshot = model.analysisSeal().programSnapshot;
    archive.placeSnapshot = placeSnapshot;
    archive.input = bytes.substr(format.size());
    contents(program, archive);
    if (!archive.input.empty())
      return {};
    program.target_ = model.analysisSeal().target;
    program.semanticSnapshot_ = archive.snapshot;
    if (decodedBytes)
      *decodedBytes = sizeof(MirProgram) + initialBudget - archive.budget;
    return program;
  } catch (const BadArchive &) {
    return {};
  }
}

std::string StagedProgramCodec::encode(const MirProgram &program,
                                       const SemanticModel &model,
                                       const StagedLocals &locals) {
  try {
    Archive<false> archive;
    archive.model = &model;
    archive.locals = &locals;
    archive.output.assign(format);
    archive.snapshot = program.semanticSnapshot();
    archive.placeSnapshot = program.module().placeDomain.snapshot;
    contents(program, archive);
    return std::move(archive.output);
  } catch (const BadArchive &) {
    return {};
  }
}
std::optional<MirProgram>
StagedProgramCodec::decode(std::string_view bytes, const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SemanticModel &model,
                           const StagedLocals &locals) {
  if (hir.analysisSeal().programSnapshot !=
          model.analysisSeal().programSnapshot ||
      hir.analysisSeal().target != model.analysisSeal().target)
    return {};
  auto program =
      restore(bytes, model, locals, hir.module().placeDomain.snapshot);
  if (program)
    program->failureMetadata_ = metadata;
  return program;
}
} // namespace lang::mir_detail

namespace lang {
namespace {
constexpr std::string_view resultFormat = "GTI-STAGED-RESULTS-5\n";
constexpr std::string_view observedExpansionFormat =
    "GTI-STAGED-OBSERVED-EXPANSIONS-2\n";
constexpr std::size_t maxResultBytes = 8 * 1024 * 1024;
constexpr std::size_t maxResultRows = 8192;
using ResultRows = std::unordered_map<std::string, std::string>;

ResultRows readResultRows(std::string_view authenticated,
                          std::string_view format, std::string_view outline) {
  if (!authenticated.starts_with(format))
    return {};
  try {
    mir_detail::Archive<true> in;
    in.input = authenticated.substr(format.size());
    in.budget = maxResultBytes * 2;
    std::string saved;
    in.field(saved);
    if (saved != outline)
      return {};
    const auto count = in.number();
    if (count > maxResultRows)
      return {};
    ResultRows loaded;
    for (std::size_t i = 0; i < count; ++i) {
      std::string key, value;
      in.fields(key, value);
      if (!loaded.emplace(std::move(key), std::move(value)).second)
        return {};
    }
    if (in.input.empty())
      return loaded;
  } catch (const mir_detail::BadArchive &) {
    // A miss never changes the ordinary compilation path.
  }
  return {};
}

std::string writeResultRows(const ResultRows &rows, std::string_view format,
                            const std::string &outline) {
  if (outline.empty() || rows.empty())
    return {};
  mir_detail::Archive<false> out;
  out.output = format;
  out.field(outline);
  out.number(rows.size());
  for (const auto &[key, value] : rows)
    out.fields(key, value);
  return std::move(out.output);
}
} // namespace

void StagedDependencyCache::prepare(std::string outline,
                                    std::vector<bool> fixed,
                                    std::string_view authenticated,
                                    std::vector<bool> programsFixed) {
  identity = std::move(outline);
  programUnits = std::move(programsFixed);
  fixedUnits = std::move(fixed);
  setProjectUnits({});
  previous = readResultRows(authenticated, resultFormat, identity);
  current.clear();
  observedPrevious.clear();
  observedCurrent.clear();
  pendingExpansions.reset();
  independentExpansionUnits.clear();
  expansions = programs = constants = bytes = 0;
}

void StagedDependencyCache::prepareObservedExpansions(
    std::string_view authenticated, std::vector<bool> independentUnits) {
  independentExpansionUnits = std::move(independentUnits);
  observedPrevious =
      readResultRows(authenticated, observedExpansionFormat, identity);
}

std::string_view
StagedDependencyCache::findObservedExpansion(const std::string &key) const {
  const auto it = observedPrevious.find(key);
  return it == observedPrevious.end() ? std::string_view{} : it->second;
}

void StagedDependencyCache::retainObservedExpansion(const std::string &key,
                                                    std::string_view value) {
  retain(observedCurrent, key, value);
}

struct StagedDependencyCache::PendingExpansions {
  struct Row {
    std::string key, value;
    bool observed;
  };
  StagedClosureJournal<Row> rows{maxResultRows, maxResultBytes};
};

std::size_t StagedDependencyCache::expansionRoom(std::size_t keyBytes) const {
  const auto rows = pendingExpansions ? pendingExpansions->rows.remainingCount()
                                      : maxResultRows;
  const auto capacity = pendingExpansions
                            ? pendingExpansions->rows.remainingBytes()
                            : maxResultBytes;
  if (current.size() + observedCurrent.size() >= rows || bytes >= capacity ||
      keyBytes >= capacity - bytes)
    return 0;
  return capacity - bytes - keyBytes;
}

std::function<void(StagedDependencyCache &)>
StagedDependencyCache::deferExpansion(std::string key, std::string value,
                                      bool observed) {
  if (key.empty() || value.empty() || value.size() > expansionRoom(key.size()))
    return {};
  if (!pendingExpansions)
    pendingExpansions = std::make_shared<PendingExpansions>();
  const auto size = key.size() + value.size();
  auto row = std::make_shared<const PendingExpansions::Row>(
      PendingExpansions::Row{std::move(key), std::move(value), observed});
  auto reserved = pendingExpansions->rows.reserve(std::move(row), size);
  if (!reserved)
    return {};
  return [owner = std::weak_ptr(pendingExpansions),
          reserved = std::move(reserved)](StagedDependencyCache &cache) {
    const auto journal = owner.lock();
    if (auto row = reserved->take();
        row && journal && journal == cache.pendingExpansions) {
      if (row->observed)
        cache.retainObservedExpansion(row->key, row->value);
      else
        cache.retain(row->key, row->value);
    }
  };
}

std::string StagedDependencyCache::observedExpansionSnapshot() const {
  return writeResultRows(observedCurrent, observedExpansionFormat, identity);
}

void StagedDependencyCache::setProjectUnits(std::vector<ProjectUnit> units) {
  projectUnits = std::move(units);
  projectMacroInputs.clear();
}

std::string_view StagedDependencyCache::projectMacroInput(std::size_t unit) {
  if (!unit || unit >= projectUnits.size())
    return {};
  auto [entry, inserted] = projectMacroInputs.try_emplace(unit);
  if (!inserted)
    return entry->second;

  std::vector<bool> seen(projectUnits.size());
  std::vector<std::size_t> pending{unit};
  while (!pending.empty()) {
    const auto current = pending.back();
    pending.pop_back();
    if (!current || current >= projectUnits.size() ||
        projectUnits[current].sourceDigest.size() != 64)
      return {};
    if (seen[current])
      continue;
    seen[current] = true;
    const auto &dependencies = projectUnits[current].dependencies;
    pending.insert(pending.end(), dependencies.begin(), dependencies.end());
  }

  // The surrounding authenticated outline binds the graph, its order,
  // target, embeddings and declarations. This row adds the exact source
  // bytes omitted from that outline for editable bodies in the closure.
  llvm::SHA256 hash;
  for (std::size_t i = 1; i < projectUnits.size(); ++i)
    if (seen[i]) {
      const auto &digest = projectUnits[i].sourceDigest;
      hash.update(llvm::ArrayRef<std::uint8_t>(
          reinterpret_cast<const std::uint8_t *>(digest.data()),
          digest.size()));
    }
  const auto digest = hash.final();
  entry->second.assign(reinterpret_cast<const char *>(digest.data()),
                       digest.size());
  return entry->second;
}

std::string_view StagedDependencyCache::find(const std::string &key) const {
  const auto it = previous.find(key);
  return it == previous.end() ? std::string_view{} : it->second;
}

void StagedDependencyCache::retain(const std::string &key,
                                   std::string_view value) {
  retain(current, key, value);
}

void StagedDependencyCache::retain(Rows &rows, const std::string &key,
                                   std::string_view value) {
  if (key.empty() || value.empty() || value.size() > expansionRoom(key.size()))
    return;
  if (rows.try_emplace(key, value).second)
    bytes += key.size() + value.size();
}

std::string StagedDependencyCache::snapshot() {
  if (identity.empty() || current.empty())
    return {};
  // Keep previously authenticated program links across body edits that
  // temporarily skip their macro. Current entries get first claim on both
  // bounds. No previous syntax or constant is carried over this way.
  if (!programUnits.empty())
    for (const auto &[key, value] : previous)
      if (key.starts_with(programPrefix))
        retain(key, value);
  return writeResultRows(current, resultFormat, identity);
}

std::string stagedQueryIdentity(StagedConstantQuery q) {
  try {
    mir_detail::Archive<false> out;
    std::ranges::sort(q.functions);
    std::ranges::sort(q.constructors);
    std::ranges::sort(q.visibleFunctions);
    std::ranges::sort(q.visibleConstructors);
    out.fields(q.unit, q.offset, q.function, q.constructor, q.constructedType,
               q.typeArguments, q.valueArguments, q.parameterTypes, q.kind,
               q.directInitialization, q.arguments, q.receiver, q.concrete,
               q.visibleFunctions, q.visibleConstructors, q.functions,
               q.constructors, q.limits, q.bindings);
    const auto substitution = [&](const auto &map) {
      std::vector<GenericParameterId> keys;
      for (const auto &[id, _] : map)
        keys.push_back(id);
      std::ranges::sort(keys);
      out.field(keys);
      for (auto id : keys)
        out.field(map.at(id));
    };
    substitution(q.substitution.types);
    substitution(q.substitution.values);
    const auto digest = llvm::SHA256::hash(llvm::ArrayRef<std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(out.output.data()),
        out.output.size()));
    return "constant:" +
           std::string(reinterpret_cast<const char *>(digest.data()),
                       digest.size());
  } catch (const mir_detail::BadArchive &) {
    return {};
  }
}

namespace {
template <class T>
std::string encodeResult(const T &result,
                         std::size_t maximumBytes = mir_detail::limit) {
  try {
    mir_detail::Archive<false> out;
    out.writeLimit = std::min(maximumBytes, mir_detail::limit);
    mir_detail::Archive<false>::Sources sources;
    if constexpr (std::same_as<T, StagedExpansion>)
      out.sources = &sources;
    out.field(result);
    return std::move(out.output);
  } catch (const mir_detail::BadArchive &) {
    return {};
  }
}

template <class T> std::optional<T> decodeResult(std::string_view bytes) {
  if (bytes.empty())
    return {};
  try {
    mir_detail::Archive<true> in;
    in.input = bytes;
    in.budget = maxResultBytes * 4;
    T result;
    mir_detail::Archive<true>::Sources sources;
    if constexpr (std::same_as<T, StagedExpansion>)
      in.sources = &sources;
    in.field(result);
    if (in.input.empty())
      return result;
  } catch (const mir_detail::BadArchive &) {
  }
  return {};
}
} // namespace
std::string encodeStagedExpansion(const StagedExpansion &result,
                                  std::size_t maximumBytes) {
  return encodeResult(result, maximumBytes);
}
std::optional<StagedExpansion> decodeStagedExpansion(std::string_view bytes) {
  return decodeResult<StagedExpansion>(bytes);
}
std::string encodeStagedConstant(const StagedConstantAnswer &result) {
  return encodeResult(result);
}
std::optional<StagedConstantAnswer>
decodeStagedConstant(std::string_view bytes) {
  return decodeResult<StagedConstantAnswer>(bytes);
}
} // namespace lang
