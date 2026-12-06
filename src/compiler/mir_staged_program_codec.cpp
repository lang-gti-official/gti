#include "mir_staged_program_codec.h"
#include "gti/staged_dependency_cache.h"
#include "mir_archive.h"
#include <llvm/ADT/ArrayRef.h>
#include <llvm/Support/SHA256.h>

namespace lang::mir_detail {
using wire::Archive;
using wire::BadArchive;
constexpr std::string_view format = "GTI-STAGED-MIR-1\n";
template <class Program, class A>
void StagedProgramCodec::contents(Program &program, A &archive) {
  // Construction of the current HIR seals the snapshot, target and failure
  // table. Every remaining interpreter or verification input is in the wire
  // schema; adding a MIR field breaks this structured binding.
  auto &[foreignStorage, nativeObjectLayout, semanticSnapshot, valid,
         sourceDebugProfile, target, executionProfile, programKind,
         failureMetadata, embeddingPlan, programInitialization,
         hostedStartupPlan, hostedStartupBody, moduleBody, threadLocalStorage,
         payloadEnums, integralEnums, classes, noAmbientStorageImports,
         functions, nativeCallbacks, threadTasks, constructors, destructors,
         lambdas] = program;
  archive.fields(foreignStorage, nativeObjectLayout, valid, sourceDebugProfile,
                 executionProfile, programKind, embeddingPlan,
                 programInitialization, hostedStartupPlan, hostedStartupBody,
                 moduleBody, threadLocalStorage, payloadEnums, integralEnums,
                 classes, noAmbientStorageImports, functions, nativeCallbacks,
                 threadTasks, constructors, destructors, lambdas);
}

std::string StagedProgramCodec::encode(const MirProgram &program) {
  try {
    Archive<false> archive;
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
                           const SemanticModel &model) {
  if (bytes.size() > wire::limit || !bytes.starts_with(format))
    return {};
  try {
    MirProgram program;
    Archive<true> archive;
    archive.model = &model;
    archive.snapshot = hir.analysisSeal().programSnapshot;
    archive.placeSnapshot = hir.module().placeDomain.snapshot;
    archive.input = bytes.substr(format.size());
    contents(program, archive);
    if (!archive.input.empty())
      return {};
    program.target_ = hir.analysisSeal().target;
    program.semanticSnapshot_ = archive.snapshot;
    program.failureMetadata_ = metadata;
    return program;
  } catch (const BadArchive &) {
    return {};
  }
}
} // namespace lang::mir_detail

namespace lang {
namespace {
constexpr std::string_view resultFormat = "GTI-STAGED-RESULTS-1\n";
constexpr std::size_t maxResultBytes = 8 * 1024 * 1024;
constexpr std::size_t maxResultRows = 8192;
} // namespace

void StagedDependencyCache::prepare(std::string outline,
                                    std::vector<bool> fixed,
                                    std::string_view authenticated) {
  identity = std::move(outline);
  fixedUnits = std::move(fixed);
  previous.clear();
  current.clear();
  expansions = constants = bytes = 0;
  if (!authenticated.starts_with(resultFormat))
    return;
  try {
    mir_detail::Archive<true> in;
    in.input = authenticated.substr(resultFormat.size());
    in.budget = maxResultBytes * 2;
    std::string saved;
    in.field(saved);
    if (saved != identity)
      return;
    const auto count = in.number();
    if (count > maxResultRows)
      return;
    decltype(previous) loaded;
    for (std::size_t i = 0; i < count; ++i) {
      std::string key, value;
      in.fields(key, value);
      if (!loaded.emplace(std::move(key), std::move(value)).second)
        return;
    }
    if (in.input.empty())
      previous = std::move(loaded);
  } catch (const mir_detail::BadArchive &) {
    // A miss never changes the ordinary compilation path.
  }
}

std::string_view StagedDependencyCache::find(const std::string &key) const {
  const auto it = previous.find(key);
  return it == previous.end() ? std::string_view{} : it->second;
}

void StagedDependencyCache::retain(const std::string &key,
                                   std::string_view value) {
  if (key.empty() || value.empty() || current.size() >= maxResultRows ||
      key.size() > maxResultBytes - bytes ||
      value.size() > maxResultBytes - bytes - key.size())
    return;
  if (current.try_emplace(key, value).second)
    bytes += key.size() + value.size();
}

std::string StagedDependencyCache::snapshot() const {
  if (identity.empty() || current.empty())
    return {};
  mir_detail::Archive<false> out;
  out.output = resultFormat;
  out.field(identity);
  out.number(current.size());
  for (const auto &[key, value] : current)
    out.fields(key, value);
  return std::move(out.output);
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
template <class T> std::string encodeResult(const T &result) {
  try {
    mir_detail::Archive<false> out;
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
    in.field(result);
    if (in.input.empty())
      return result;
  } catch (const mir_detail::BadArchive &) {
  }
  return {};
}
} // namespace
std::string encodeStagedExpansion(const StagedExpansion &result) {
  return encodeResult(result);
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
