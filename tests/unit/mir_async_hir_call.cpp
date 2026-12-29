// HIR input identity rejects same-typed substitutions that MIR staging allows.
#include "../../src/compiler/mir_async_hir_call_observer.h"
#include "../native_check_test_support.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>

GTI_UNIT_TEST(mir_async_hir_call_correspondence) {
  using namespace lang;
  using namespace lang::mir_detail;
  int failures = 0;
  std::size_t checked = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const auto &function : hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != "main")
        continue;
      const MirBodyAddress caller{MirBodyKind::Function, function.id};
      const auto *body = findMirBody(mir, caller);
      if (!body) {
        ++failures;
        continue;
      }
      for (const auto &block : body->blocks)
        for (const auto &call : block.instructions) {
          if (!call.functionTarget)
            continue;
          const auto *target = mir.findFunctionInstance(*call.functionTarget);
          if (!target || !target->body.async)
            continue;
          ++checked;
          const auto proof =
              observeAsyncRampCallFromHir(hir, mir, caller, call.id);
          if (!proof || proof->occurrences.size() != 2) {
            ++failures;
            continue;
          }
          failures +=
              observeAsyncRampCallFromHir(hir, mir, caller, call.id) != proof;
          failures += proof->retained != std::vector<std::size_t>{0, 1};
          const auto stageIn = [&](MirProgram &changed,
                                   std::size_t lane) -> MirInstruction * {
            auto *edited = findMirBody(changed, caller);
            for (auto &b : edited->blocks)
              for (auto &i : b.instructions)
                if (i.id == proof->occurrences[lane].stage)
                  return &i;
            return nullptr;
          };
          // Change the physical argument but retain its type, role and HIR
          // tags.
          MirProgram substitution = mir;
          auto *first = stageIn(substitution, 0);
          auto *second = stageIn(substitution, 1);
          if (!first || !second || first->operands.size() != 1 ||
              second->operands.size() != 1) {
            ++failures;
            continue;
          }
          first->operands.front() = second->operands.front();
          failures +=
              !observeDirectAsyncRampCall(substitution, caller, call.id);
          failures +=
              observeAsyncRampCallFromHir(hir, substitution, caller, call.id)
                  .has_value();
          MirProgram swapped = mir;
          first = stageIn(swapped, 0);
          second = stageIn(swapped, 1);
          std::swap(first->operands.front(), second->operands.front());
          failures += !observeDirectAsyncRampCall(swapped, caller, call.id);
          failures += observeAsyncRampCallFromHir(hir, swapped, caller, call.id)
                          .has_value();
          MirProgram missing = mir;
          stageIn(missing, 0)->operands.clear();
          failures += observeAsyncRampCallFromHir(hir, missing, caller, call.id)
                          .has_value();
          MirProgram retagged = mir;
          first = stageIn(retagged, 0);
          second = stageIn(retagged, 1);
          first->hirValue = second->hirValue;
          failures +=
              observeAsyncRampCallFromHir(hir, retagged, caller, call.id)
                  .has_value();
          // Cached key corruption cannot invent a semantic source.
          MirProgram root = mir;
          auto *rootBody = findMirBody(root, caller);
          const auto placeId = proof->occurrences[0].source.place;
          auto *place = const_cast<MirPlace *>(rootBody->findPlace(placeId));
          if (!place || !place->key) {
            ++failures;
            continue;
          }
          ++place->key->root;
          failures += observeAsyncRampCallFromHir(hir, root, caller, call.id)
                          .has_value();
          // Constant-index evidence cannot hide a shifted dynamic index.
          MirPlace indexed = *body->findPlace(placeId);
          if (!indexed.key) {
            ++failures;
            continue;
          }
          indexed.projections.push_back(
              {.kind = MirProjectionKind::Index, .constantIndex = 0});
          indexed.key->projections.push_back(
              {.kind = PlaceProjectionKind::ConstantIndex, .index = 0});
          failures += !asyncSourcePlace(function.body, indexed);
          indexed.projections.back().index = 1;
          failures += asyncSourcePlace(function.body, indexed).has_value();
          indexed.projections.back().index = 0;
          indexed.projections.back().selection = 1;
          failures += asyncSourcePlace(function.body, indexed).has_value();
          indexed.projections.back().selection = 0;
          indexed.key->domain = {};
          HirBody unqualified = function.body;
          unqualified.placeDomain = {};
          failures += asyncSourcePlace(unqualified, indexed).has_value();
          // Missing HIR call-plan evidence is not interpreted as empty.
          HirProgram unavailable = hir;
          auto *h = const_cast<HirFunctionInstance *>(
              unavailable.findFunctionInstance(function.id));
          auto *written =
              const_cast<HirValue *>(h->body.findValue(call.hirValue));
          if (!written) {
            ++failures;
            continue;
          }
          written->callPlan.reset();
          failures +=
              observeAsyncRampCallFromHir(unavailable, mir, caller, call.id)
                  .has_value();
          MirProgram unsupported = mir;
          auto *unsupportedBody = findMirBody(unsupported, caller);
          place = const_cast<MirPlace *>(unsupportedBody->findPlace(placeId));
          place->root = MirPlaceRootKind::Temporary;
          failures +=
              observeAsyncRampCallFromHir(hir, unsupported, caller, call.id)
                  .has_value();
        }
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = gti_test::analyzeAdmitted(
      options, std::filesystem::current_path() / "async-hir-call.gti", R"gti(
import std.async;
async int32_t read_pair(int32_t& a, int32_t& b) { return a + b; }
async int32_t main() {
  int32_t first = 1;
  int32_t second = 2;
  auto pending = read_pair(first, second);
  return await pending;
}
)gti",
      {root / "prelude.gti"}, {}, {root});
  for (const auto &diagnostic : result.diagnostics)
    failures += diagnostic.severity == DiagnosticSeverity::Error;
  failures += checked != 1;
  return failures;
}
