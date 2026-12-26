// Global output records use each invocation's actual fresh signature slots,
// including two calls of the same callee in one caller.
#include "../../src/compiler/mir_invocation_queries.h"
#include "../../src/compiler/regions/globals.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/region_global_effects.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <set>

GTI_UNIT_TEST(region_global_call_slot_mapping) {
  using namespace lang;
  using namespace lang::regions;
  std::vector<CallSlots> calls;
  std::size_t regionCount = 0;
  bool verified = false;
  bool outputMapped = false;
  bool inputMapped = false;
  bool immutableInput = true;
  bool pointsMapped = true;
  bool invocationsMapped = true;
  std::vector<std::set<LoanIndex>> origins;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    HirFunctionInstanceId target = 0;
    for (const auto &function : hir.functionInstances())
      if (function.source && function.source->name().lexeme == "identity")
        target = function.id;
    TypeTable types(mir, schemes);
    for (const auto &function : hir.functionInstances()) {
      if (!function.source)
        continue;
      const std::string name = function.source->name().lexeme;
      if (name != "main" && name != "identity" && name != "fill")
        continue;
      auto generated =
          generateBody(hir, mir, types, {MirBodyKind::Function, function.id},
                       {}, {}, &function.body, {});
      if (name != "main") {
        for (const auto &[region, slots] : generated.globalOutputSlots)
          for (const auto &[kind, slot] : slots) {
            if (name == "identity" && kind == RegionGlobalOutput::Kind::Result)
              outputMapped |= !generated.positionOf.contains(region) &&
                              slot < generated.signature->unwritten.size();
            if (name == "identity" &&
                kind == RegionGlobalOutput::Kind::MutableInput)
              immutableInput = false;
            if (name == "fill" &&
                kind == RegionGlobalOutput::Kind::MutableInput)
              inputMapped |= generated.positionOf.contains(region) &&
                             generated.positionOf.at(region) == slot;
          }
        continue;
      }
      const auto *body = findMirBody(mir, {MirBodyKind::Function, function.id});
      mir_detail::MirInvocationQueries queries(mir);
      const auto invocations =
          bodyGlobalInvocations(*body, mir, types, queries);
      regionCount = generated.problem.regions.size();
      const auto solution = solve(generated.problem);
      verified = !verifySolution(generated.problem, solution);
      for (auto &call : generated.callSlots)
        if (call.callee == CalleeKey{MirBodyKind::Function, target}) {
          pointsMapped &=
              generated.instructionPoints.contains(call.instruction) &&
              generated.instructionPoints.at(call.instruction) == call.at;
          const auto invocation = std::ranges::find(
              invocations, call.instruction, &GlobalInvocation::instruction);
          invocationsMapped &=
              invocation != invocations.end() && invocation->direct.known &&
              std::ranges::find(invocation->invokes, call.callee) !=
                  invocation->invokes.end();
          std::set<LoanIndex> held;
          if (!call.regions.empty())
            for (const auto &batch : solution.batches) {
              if (batch.callers)
                continue;
              for (const auto &holding : batch.holdings)
                if (holding.region == call.regions[0] &&
                    holding.range.first <= call.at &&
                    call.at <= holding.range.last)
                  for (std::size_t bit = 0; bit < batch.sources.size(); ++bit)
                    if (holding.loans & (std::uint64_t{1} << bit))
                      held.insert(batch.sources[bit]);
            }
          origins.push_back(std::move(held));
          calls.push_back(std::move(call));
        }
    }
  };
  const auto result = Frontend(options).analyze("global-call-slots.gti", R"(
class View<lifetime a> { public: int&<a> value; View(int&<a> value) : value(value) {} };
View<a> identity<lifetime a>(View<a> value) { return value; }
void fill<lifetime a>(mut View<a>& out, View<a> value) { out = value; }
int main() { int first = 1; int second = 2;
  View<_> one{first}; View<_> two{second};
  auto a = identity(one); auto b = identity(two);
  mut View<_> out{first}; fill(out, one); return a.value + b.value + out.value; }
)");
  if (!result.canGenerateCode() || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  if (!outputMapped || !inputMapped || !pointsMapped || !immutableInput ||
      !invocationsMapped)
    return 8;
  if (!verified || calls.size() != 2 || calls[0].regions.empty() ||
      calls[1].regions.size() != calls[0].regions.size() ||
      calls[0].instruction == calls[1].instruction ||
      calls[0].at == calls[1].at)
    return 2;
  // Each recorded slot is also the one ordinary argument flow reaches.
  // Distinct argument borrows cannot collapse into one cross-call slot.
  if (origins.size() != 2 || origins[0].empty() || origins[1].empty())
    return 6;
  for (const LoanIndex loan : origins[0])
    if (origins[1].contains(loan))
      return 7;
  RegionGlobalEffects output{.known = true};
  output.outputs.push_back(
      {RegionGlobalOutput::Kind::Result, 0, {"a global", {}}, false});
  std::vector<std::size_t> remapped;
  for (const auto &call : calls) {
    std::vector<std::optional<std::size_t>> positions;
    for (const Region region : call.regions)
      positions.emplace_back(region);
    const auto instantiated =
        remapRegionGlobalEffects(&output, positions, regionCount);
    if (!instantiated || instantiated->outputs.size() != 1 ||
        instantiated->outputs[0].slot != call.regions[0])
      return 3;
    remapped.push_back(instantiated->outputs[0].slot);
    positions[0].reset();
    if (remapRegionGlobalEffects(&output, positions, regionCount))
      return 4;
  }
  return remapped[0] != remapped[1] ? 0 : 5;
}
