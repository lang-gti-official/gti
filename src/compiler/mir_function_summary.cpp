#include "mir_function_summary.h"
#include "mir_verification_queries.h"

namespace lang::mir_detail {

std::optional<std::size_t>
MirFunctionSummary::copiedParameter(const MirFunctionInstance &function) {
  return mir_detail::copiedReferenceParameter(function);
}

std::optional<std::size_t> CallRetention::parameter(MirCarrierRoot root) const {
  auto it = formals.find(root);
  return it == formals.end() ? std::nullopt : std::optional{it->second};
}

CallRetention
MirFunctionSummary::projectRetention(const MirFunctionInstance &function,
                                     const MirRetainingStoreEffects &proof) {
  CallRetention result{.effects = proof.effects,
                       .returnedOrigins = proof.returnedOrigins,
                       .complete = proof.complete};
  const auto map = [&](MirCarrierRoot root) {
    if (auto index =
            mirRetainingParameterIndex(function.body, function.parameterTypes,
                                       function.parameterBindings, root))
      result.formals.emplace(root, *index);
  };
  for (const auto &effect : result.effects) {
    map(effect.destination);
    map(effect.source);
  }
  if (result.returnedOrigins)
    for (const auto &root : *result.returnedOrigins)
      map(root);
  return result;
}

MirFunctionSummary MirFunctionSummary::derive(
    const MirFunctionInstance &function, MirCarrierAnalysis &analysis,
    MirStorageSummary storage, OwnedContentInputs ownedContents) {
  return {.contract = function,
          .copiedReferenceParameter = copiedParameter(function),
          .retention =
              projectRetention(function, analysis.retainingStores(function.id)),
          .ownedContents = std::move(ownedContents),
          .storage = std::move(storage)};
}

} // namespace lang::mir_detail
