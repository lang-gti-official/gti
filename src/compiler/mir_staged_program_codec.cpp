#include "mir_staged_program_codec.h"
#include "gti/compiled_template_body.h"
#include "gti/macro_inputs.h"
#include "gti/region_relations.h"
#include "gti/source_graph.h"
#include "gti/staged_dependency_cache.h"
#include "mir_carrier_flow.h"
#include "staged_closure_journal.h"
#include "staged_dependency_results.h"
#include <llvm/ADT/ArrayRef.h>
#include <llvm/Support/SHA256.h>

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace lang::mir_detail {
namespace {
// All values use an explicit wire representation. The serialized program has
// no host addresses, ABI padding, current invocation syntax or cache-owned
// authority. Limit input-driven allocation as well as encoded size.
constexpr size_t limit = 64 * 1024 * 1024;
constexpr std::string_view format = "GTI-STAGED-MIR-8\n";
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
CONTAINER(std::set, Set)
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
  // A row comes from the interface of a compiled scalar library, whose
  // functions a macro can call. It is checked against the caller's numbering
  // of lifetimes wherever it is used (regionRelationsForCall).
  template <class Rows> void relations(Rows &rows) {
    if constexpr (Read) {
      for (auto count = number(); count != 0; --count) {
        typename Rows::key_type body;
        std::string text;
        fields(body.first, body.second, text);
        if (!rows.empty() && !(rows.rbegin()->first < body))
          throw BadArchive{};
        try {
          rows.emplace_hint(rows.end(), body, decodeRegionRelations(text));
        } catch (const std::invalid_argument &) {
          throw BadArchive{};
        }
      }
    } else {
      number(rows.size());
      for (const auto &[body, row] : rows)
        fields(body.first, body.second, encodeRegionRelations(row));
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
    requires std::same_as<std::remove_cv_t<V>, MirScopeEnds>
  void record(V &) {}
  template <class V>
    requires std::same_as<std::remove_cv_t<V>, MirFunctionInstance>
  void record(V &v) {
    // A structured binding cannot name a base and a member together. The
    // base has its own; a second member would accept a third initializer.
    static_assert(
        !requires {
          std::remove_cv_t<V>{MirFunctionContract{}, MirBody{}, {}};
        }, "a new MirFunctionInstance field must be archived");
    using Base =
        std::conditional_t<std::is_const_v<V>, const MirFunctionContract,
                           MirFunctionContract>;
    record(static_cast<Base &>(v));
    fields(v.body);
  }
  MIR_RECEIPT_FIELDS(ObjectLayout, size, alignment, valid)
  MIR_RECEIPT_FIELDS(VerifiedMacroUnit::Layout, type, object, native)
  MIR_RECEIPT_FIELDS(VerifiedMacroUnit::Dependency, id, path, package,
                     relativePath, compilerTrusted, imports)
  MIR_RECEIPT_FIELDS(VerifiedMacroUnit::Origin, value, token)
  MIR_RECEIPT_FIELDS(VerifiedMacroUnit::StatementOrigin, kind, owner, statement,
                     condition, value)
  MIR_RECEIPT_FIELDS(RelatedDiagnostic, span, message)
  MIR_RECEIPT_FIELDS(FixIt, span, replacement, message, preferred,
                     applicability, repairId)
  template <class V>
    requires std::same_as<std::remove_cv_t<V>, Diagnostic>
  void record(V &v) {
    auto &[code, phase, severity, group, primary, message, related, fixes,
           hints, tags, missing, enumerator, constructor, local, omitted,
           continuation] = v;
    // A staged diagnostic retains its original wire format. Only a fresh
    // semantic check can establish permission to continue into lowering.
    if constexpr (!std::is_const_v<V>)
      continuation = DiagnosticContinuation::RequiresStructure;
    fields(code, phase, severity, group, primary, message, related, fixes,
           hints, tags, missing, enumerator, constructor, local, omitted);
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
      !packageDestructors.empty())
    throw BadArchive{};
  archive.fields(foreignStorage, nativeObjectLayout, valid, sourceDebugProfile,
                 executionProfile, programKind, embeddingPlan,
                 programInitialization, textStaticSymbols, hostedStartupPlan,
                 hostedStartupBody, moduleBody, threadLocalStorage,
                 payloadEnums, integralEnums, classes, noAmbientStorageImports,
                 functions, nativeCallbacks, threadTasks, constructors,
                 destructors, lambdas);
  archive.relations(regionRelations);
}

namespace {
template <class A>
void invocationFields(A &archive, MacroInvocation &invocation) {
  auto &[key, root] = invocation;
  archive.fields(key, root);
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

namespace {
// Write or read every fact a build publishes from a proof.
template <class Effects, class A> void publications(Effects &effects, A &a) {
  auto &[program, programs, residents, complete] = effects;
  // Only complete effects are saved.
  static_cast<void>(complete);
  auto rows = programs.size(), kept = residents.size();
  a.fields(program, rows, kept);
  const auto facts = [&](auto &row) {
    auto &[key, bytes, prepared, macro, verified, receipts, boundaries,
           checks] = row;
    // The rows below keep the order of the checks.
    static_cast<void>(boundaries);
    static_cast<void>(checks);
    a.fields(key, bytes, prepared, macro, verified);
    return receipts.size();
  };
  if constexpr (std::is_const_v<Effects>) {
    for (const auto &row : programs) {
      auto count = facts(row);
      a.fields(count);
      for (const auto &[receipt, finished] : row.receipts)
        a.fields(receipt, finished);
      const auto checks = row.ordered();
      count = checks.size();
      a.fields(count);
      for (const auto &[boundary, finished] : checks)
        a.fields(boundary.first, boundary.second, finished);
    }
    for (const auto &[query, resident] : residents)
      a.fields(query, resident.depth, resident.pendingCallees, resident.native);
  } else {
    while (rows--) {
      auto &row = programs.emplace_back();
      auto count = facts(row);
      std::string name;
      bool finished = false;
      for (a.fields(count); count; --count) {
        a.fields(name, finished);
        row.receipts.emplace(name, finished);
      }
      std::vector<std::size_t> boundary;
      for (a.fields(count); count; --count) {
        a.fields(name, boundary, finished);
        row.check(name, boundary, finished);
      }
    }
    while (kept--) {
      std::string query;
      StagedEffects::Resident resident;
      a.fields(query, resident.depth, resident.pendingCallees, resident.native);
      residents.emplace(std::move(query), std::move(resident));
    }
  }
}
} // namespace

template <class Unit, class Proof, class A>
void StagedProgramCodec::producer(Unit &unit, Proof &proof, A &a) {
  // The complete verified graph, including dormant helpers and failure maps.
  // Symbol numbers are private to this graph. No restored symbol is exported
  // to the caller or resolved against a different session's local variables.
  // This one function writes and reads the record. Adding a field to the unit
  // or the proof breaks these structured bindings: archive it below, or say
  // here why it is not saved.
  auto &[mir, root, types, input, host, layouts, origins, statements, names,
         services, restrictions, identity, sources] = unit;
  auto &[proved, steps, native, warnings, pendingCallees, effects, consulted] =
      proof;
  // Every unit takes the running compiler's host when it is constructed.
  static_cast<void>(host);
  // The unit itself: seal() passes it here and load() attaches it.
  static_cast<void>(proved);
  contents(mir, a);
  auto &[failureIdentity, serialization, failureSources, sites, failureOrigins,
         callers, outcomes] = mir.failureMetadata_;
  a.fields(failureIdentity, serialization, failureSources, sites,
           failureOrigins, callers, outcomes, root, types, input, layouts,
           origins);
  // The statements locate a stop at a block terminator. No program is known to
  // show their loss: they only add the location of empty jump blocks, and no
  // step budget tried stops there. procedural_proof checks the archive itself.
  a.fields(statements, names, services, restrictions, identity, sources, steps,
           native, warnings, pendingCallees, consulted);
  publications(effects, a);
}

namespace {
// Private imports also matter: a helper can see declarations the root
// cannot. Keep module implementations and their interfaces together.
std::unordered_set<SourceUnitId> producerClosure(const SourceGraph &graph,
                                                 SourceUnitId definition) {
  std::unordered_multimap<SourceUnitId, SourceUnitId> dependencies;
  for (const auto &edge : graph.dependencyEdges())
    dependencies.emplace(edge.source, edge.target);
  for (const auto &pair : graph.moduleImplementations()) {
    dependencies.emplace(pair.interfaceUnit, pair.implementationUnit);
    dependencies.emplace(pair.implementationUnit, pair.interfaceUnit);
  }
  std::unordered_set<SourceUnitId> keep;
  std::vector<SourceUnitId> pending{definition};
  for (const auto &unit : graph.sourceUnits())
    if (unit.prelude)
      pending.push_back(unit.id);
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (!keep.insert(id).second)
      continue;
    const auto [first, last] = dependencies.equal_range(id);
    for (auto it = first; it != last; ++it)
      pending.push_back(it->second);
  }
  return keep;
}

// Return separately framed source slices. A body edit may change its length,
// but may never move text across a declaration boundary without a key change.
std::vector<std::string_view> callerSlices(const SourceUnit &unit,
                                           std::string_view source,
                                           const Program &program) {
  const auto &decls = program.declarations();
  if (unit.declarationStart > decls.size() ||
      unit.declarationCount > decls.size() - unit.declarationStart)
    return {};
  std::vector<std::string_view> slices;
  size_t start = 0;
  for (size_t i = 0; i < unit.declarationCount; ++i) {
    const auto *fn =
        stmtAs<FunctionDecl>(decls[unit.declarationStart + i].get());
    if (!fn || !fn->body() || !fn->body()->extent() || fn->isConstexpr() ||
        fn->isMacro() || fn->definitionOwner() || fn->operatorName() ||
        !fn->sourceGenericParameters().empty() ||
        fn->returnType().name.last().kind == TokenKind::AUTO)
      continue;
    const auto &body = *fn->body()->extent();
    if (body.source != unit.path.string() || body.start < start ||
        body.end > source.size() || body.start >= body.end ||
        source[body.start] != '{' || source[body.end - 1] != '}')
      return {};
    slices.push_back(source.substr(start, body.start + 1 - start));
    start = body.end - 1;
  }
  if (!slices.empty())
    slices.push_back(source.substr(start));
  return slices;
}
} // namespace

// Use the complete ordered source and availability environment. This is
// deliberately stronger than a list of selected callees: a newly visible
// overload or a previously unsuccessful lookup can change a generic body.
std::string StagedProgramCodec::producerInputs(
    const SourceGraph &graph, const SourceManager &sources,
    const TargetInfo &target, const SyntaxCapture *capture,
    SourceUnitId definition, const VerifiedMacroUnit::SyntaxTypes &types,
    std::vector<FunctionId> pending, size_t depth, const Program *program) {
  try {
    Archive<false> a;
    const auto &layout = target.dataLayout;
    std::ranges::sort(pending);
    a.fields(target.os, target.vendor, target.arch, target.executionProfile,
             target.runtimeCapabilities, target.build, layout.supported(),
             layout.endianness(), layout.pointerWidthBits(), types, pending,
             depth, graph.entryUnit(), graph.preludeRoots());
    for (size_t i = 0; i < targetScalarKindCount; ++i)
      a.fields(layout.scalarLayout(static_cast<TargetScalarKind>(i)));
    const auto hash = [&](std::string_view bytes) {
      a.fields(llvm::SHA256::hash(llvm::ArrayRef<std::uint8_t>(
          reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size())));
    };
    const char *validation = std::getenv("GTI_COMPILER_VALIDATION");
    a.fields(std::string(validation ? validation : ""),
             graph.compilationOrder());
    const auto keep = producerClosure(graph, definition);
    struct CallerPrefix {
      std::size_t bytes;
      int lines;
    };
    std::unordered_map<SourceUnitId, CallerPrefix> prefixes;
    a.fields(graph.sourceUnits().size());
    for (const auto &u : graph.sourceUnits()) {
      const auto path = u.path.string();
      const auto *source = sources.find(path);
      if (!source || !u.sourceDigest || !u.syntaxDigest)
        return {};
      // Retain package and recorded-body facts that affect semantic body
      // analysis.
      a.fields(u.id, u.moduleId, path, graph.isCompilerTrusted(u.id),
               u.packageIdentity, u.packageRelativePath, u.role, u.entry,
               u.prelude, u.standardLibraryName, u.compiledScalarInterface,
               u.verifiedPackageBodies, u.recordedBodies, u.declarationStart,
               u.declarationCount);
      const CompiledDeclarationFacts &facts = u.compiledDeclarations;
      a.fields(facts.noAmbientStorage, facts.relationPositions.size());
      for (const auto &[at, positions] : facts.relationPositions)
        a.fields(at, positions);
      a.fields(u.embeddedFiles.size());
      for (const auto &file : u.embeddedFiles) {
        if (!file.bytes)
          return {};
        a.fields(file.keyword, file.storageOffset, file.spelling);
        hash(*file.bytes);
      }
      a.fields(bool(u.checkedFunctions), bool(u.checkedTypes));
      if (u.checkedFunctions) {
        a.fields(u.checkedFunctions->size());
        for (const auto &[at, fn] : *u.checkedFunctions)
          a.fields(at, fn.requiresCThreadRuntime, fn.borrowContract,
                   fn.nativeEntry, fn.accessesStorage);
      }
      if (u.checkedTypes) {
        a.fields(u.checkedTypes->classes.size());
        for (const auto &[at, traits] : u.checkedTypes->classes)
          a.fields(at, traits);
      }
      // An ordinary runtime body in a downstream application module cannot
      // supply code to this producer. Keep all declarations and every
      // compile-time body, including negative lookup candidates. The caller
      // and its expansion are still checked against the actual syntax.
      std::vector<std::string_view> slices;
      if (program && graph.findUnit(definition) && !keep.contains(u.id) &&
          !graph.sameModule(definition, u.id) &&
          u.role == SourceUnitRole::Application && !u.compiledTemplate &&
          u.configurationTokens.empty() && u.inactiveSpans.empty() &&
          u.hashDirectiveFree && !u.stagedMacroSourceKey.empty())
        slices = callerSlices(u, *source, *program);
      a.fields(slices.size());
      if (!slices.empty()) {
        // Leading lexer whitespace in a downstream caller cannot affect
        // the producer. Keep comments and all text between declarations.
        auto &first = slices.front();
        const auto bytes = first.find_first_not_of(" \t\r\n");
        if (bytes == std::string_view::npos)
          return {};
        if (bytes) {
          const auto lines = std::ranges::count(first.substr(0, bytes), '\n');
          if (lines > std::numeric_limits<int>::max())
            return {};
          prefixes.emplace(u.id, CallerPrefix{bytes, static_cast<int>(lines)});
          first.remove_prefix(bytes);
        }
        for (auto slice : slices)
          hash(slice);
        continue;
      }
      // Only omit a parser-delimited argument in a distinct, unconfigured
      // entry module. Its spelling cannot declare an overload. Keep the
      // entire caller in the proof whenever provenance is ambiguous.
      const bool omit =
          capture && !u.compiledTemplate && u.configurationTokens.empty() &&
          !capture->tokens.empty() && u.id == graph.entryUnit() &&
          !graph.sameModule(u.id, definition) &&
          !graph.isVisible(definition, u.id) && u.inactiveSpans.empty() &&
          u.hashDirectiveFree &&
          capture->tokens.front().source.text() == path &&
          !capture->tokens.front().generated &&
          !capture->tokens.front().expansion &&
          capture->start <= source->size() && !capture->text.empty() &&
          std::string_view(*source).substr(
              capture->start, capture->text.size()) == capture->text;
      a.fields(omit);
      if (omit) {
        hash(std::string_view(*source).substr(0, capture->start));
        hash(std::string_view(*source).substr(capture->start +
                                              capture->text.size()));
      } else {
        a.fields(bool(u.compiledTemplate));
        if (u.compiledTemplate) {
          hash(*source);
          hash(encodeTemplateModule(*u.compiledTemplate));
        } else {
          if (u.stagedMacroSourceKey.empty())
            return {};
          a.fields(u.stagedMacroSourceKey);
        }
      }
    }
    a.fields(graph.dependencyEdges().size());
    for (const auto &edge : graph.dependencyEdges()) {
      a.fields(edge.source, edge.target, edge.kind);
      // Use the same origin for import positions as for the caller text.
      // Only the proof key changes. Diagnostics use the live graph's spans.
      const auto prefix = prefixes.find(edge.source);
      if (edge.directive && prefix != prefixes.end()) {
        const auto [bytes, lines] = prefix->second;
        auto relative = edge.directive;
        if (relative->start < bytes || relative->end < relative->start ||
            relative->line <= lines)
          return {};
        relative->start -= bytes;
        relative->end -= bytes;
        relative->line -= lines;
        a.field(relative);
      } else {
        a.field(edge.directive);
      }
      a.fields(edge.includeSpelling, edge.includeOccurrence);
    }
    a.fields(graph.imports().size());
    for (const auto &imp : graph.imports())
      a.fields(imp.requester, imp.target, imp.spelling, imp.reexport,
               imp.resolution);
    // A prior macro may have supplied a constant used by this producer.
    // Never include observations of the invocation about to execute.
    if (auto *snapshot = graph.macroInputs()) {
      for (const auto &input : snapshot->hostInputs())
        a.fields(input.root.string(), input.path, input.kind, input.digest);
    }
    return std::move(a.output);
  } catch (const BadArchive &) {
    return {};
  }
}

namespace {
// What a build may publish from a proof, tied to the program it was verified
// with. The receipts name bodies by the HIR that a restored proof does not
// have, so the program enters as the contents of each decoded body.
// Empty when a record could not have come from the verifier.
std::string publicationBinding(const MirProgram &program,
                               const StagedEffects &effects,
                               const std::vector<FunctionId> &consulted) {
  Archive<false> a;
  for (const auto &function : program.functionInstances())
    a.fields(functionBodyBindingKey(function.body, program));
  for (const auto &row : effects.programs) {
    if (row.key.empty() != row.bytes.empty())
      return {};
    for (const auto &[receipt, finished] : row.receipts)
      if (receipt.size() != functionReceiptBytes ||
          (receipt.front() != structureReceiptTag &&
           receipt.front() != loanReceiptTag))
        return {};
  }
  a.fields(consulted);
  publications(effects, a);
  const auto digest = llvm::SHA256::hash(llvm::ArrayRef<std::uint8_t>(
      reinterpret_cast<const std::uint8_t *>(a.output.data()),
      a.output.size()));
  return {reinterpret_cast<const char *>(digest.data()), digest.size()};
}
} // namespace

std::string StagedProgramCodec::seal(const MacroProof &proof) {
  try {
    Archive<false> a;
    a.snapshot = proof.unit->mir.semanticSnapshot();
    a.placeSnapshot = proof.unit->mir.module().placeDomain.snapshot;
    producer(*proof.unit, proof, a);
    const auto binding =
        publicationBinding(proof.unit->mir, proof.effects, proof.consulted);
    if (binding.empty())
      return {};
    a.field(binding);
    return std::move(a.output);
  } catch (const BadArchive &) {
    return {};
  }
}

std::optional<MacroProof>
StagedProgramCodec::load(std::string_view key, std::string_view instance,
                         const SemanticModel &model, FunctionId root,
                         const VerifiedMacroUnit::SyntaxTypes &types) {
  const auto *host = macroProofAccess();
  if (!host || key.empty())
    return {};
  auto bytes = host->read(key, instance);
  if (bytes.empty() || bytes.size() > limit)
    return {};
  try {
    Archive<true> a;
    a.model = &model;
    a.snapshot = model.analysisSeal().programSnapshot;
    a.placeSnapshot = a.snapshot;
    a.input = bytes;
    auto unit = std::unique_ptr<VerifiedMacroUnit>(
        new VerifiedMacroUnit(MirProgram{}, 1, types));
    MacroProof proof;
    producer(*unit, proof, a);
    std::string binding;
    a.field(binding);
    unit->mir.target_ = model.analysisSeal().target;
    unit->mir.semanticSnapshot_ = a.snapshot;
    auto *entry = unit->mir.findFunctionInstance(unit->root);
    if (!a.input.empty() || unit->root != 1 || !entry ||
        !entry->proceduralFunction ||
        unit->names.size() != unit->mir.functionInstances().size() ||
        entry->declaration != root || unit->types != types ||
        unit->identity.size() != 64 ||
        !verifyFailureMetadata(unit->mir.failureMetadata_).valid() ||
        binding.empty() ||
        binding !=
            publicationBinding(unit->mir, proof.effects, proof.consulted))
      return {};
    proof.unit = std::move(unit);
    return proof;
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
