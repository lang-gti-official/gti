// HIR retains repeated signature demands and separate diagnostic roots.
#include "gti/frontend.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"

#include <iostream>
#include <string_view>

GTI_UNIT_TEST(hir_demand_trace) {
  using namespace lang;
  using Kind = HirDemandTrace::Kind;
  using Phase = HirDemandTrace::Phase;

  FrontendOptions options;
  options.stopAfter = FrontendPhase::Parsing;
  const auto source = Frontend(options).analyze("demand_trace.gti", R"gti(
struct Shared { int value; };
struct DiagnosticOnly { int value; };
int first(Shared* a, Shared* b) { return 1; }
int second(Shared* a) { return 2; }
int diagnostic_only(DiagnosticOnly* a) { return 3; }
using Callback = () -> int;
extern "C" { void invoke_callback(Callback callback); }
int native_target() { return 7; }
int main() {
  unsafe { invoke_callback(native_target); }
  return first(nullptr, nullptr) + second(nullptr);
}
)gti");
  SemanticVisitor semantic(TargetInfo::host(), &source.sourceGraph, false,
                           nullptr, &source.sources);
  if (!source.sourceValid || !source.syntaxValid ||
      !semantic.check(source.program)) {
    std::cerr << "Demand trace fixture did not parse and type-check.\n";
    return 1;
  }

  const auto lowered =
      HirLowerer(TargetInfo::host(), {.reachablePrefix = true,
                                      .executableRootsOnly = true,
                                      .recordDemands = true})
          .lower(source.program, semantic.model(), semantic);
  if (!lowered.valid() || !lowered.demands || !lowered.demands->complete ||
      !lowered.reachable) {
    std::cerr << "Demand trace fixture did not produce two closed phases.\n";
    return 1;
  }
  const auto function = [](const HirProgram &program, std::string_view name) {
    for (const auto &row : program.functionInstances())
      if (row.source && row.source->name().lexeme == name)
        return row.id;
    return HirFunctionInstanceId{0};
  };
  const auto type = [](const HirProgram &program, std::string_view name) {
    for (const auto &row : program.classInstances())
      if (row.source && row.source->name().lexeme == name)
        return row.id;
    return HirClassInstanceId{0};
  };
  const auto first = function(*lowered.reachable, "first");
  const auto second = function(*lowered.reachable, "second");
  const auto main = function(*lowered.reachable, "main");
  const auto nativeTarget = function(*lowered.reachable, "native_target");
  const auto &adapters = lowered.reachable->nativeCallbackAdapters();
  const auto shared = type(*lowered.reachable, "Shared");
  const auto diagnostic = function(lowered.program, "diagnostic_only");
  const auto diagnosticType = type(lowered.program, "DiagnosticOnly");
  if (!first || !second || !main || !nativeTarget || adapters.size() != 1 ||
      adapters.front().target != nativeTarget || !shared || !diagnostic ||
      !diagnosticType || function(*lowered.reachable, "diagnostic_only") ||
      type(*lowered.reachable, "DiagnosticOnly")) {
    std::cerr << "The reachable prefix does not match the fixture.\n";
    return 1;
  }

  const auto &trace = *lowered.demands;
  const auto count = [&](HirDemandTrace::Node from, HirDemandTrace::Node to,
                         Phase phase) {
    return std::ranges::count_if(trace.edges, [&](const auto &edge) {
      return edge.from == from && edge.to == to && edge.phase == phase;
    });
  };
  const auto fromDiagnosticRoot =
      std::ranges::any_of(trace.edges, [&](const auto &edge) {
        if (edge.from.kind != Kind::Root || edge.from.id == 0 ||
            edge.from.id > trace.roots.size())
          return false;
        const auto &root = trace.roots[edge.from.id - 1];
        return root.kind == HirDemandTrace::Root::Kind::Declaration &&
               root.source && root.phase == Phase::Diagnostic &&
               edge.phase == Phase::Diagnostic &&
               edge.to == HirDemandTrace::Node{Kind::Function, diagnostic};
      });
  const auto firstCount =
      count({Kind::Function, first}, {Kind::Class, shared}, Phase::Executable);
  const auto secondCount =
      count({Kind::Function, second}, {Kind::Class, shared}, Phase::Executable);
  // Both parameter binding and its signature can demand the layout. The
  // second parameter must retain the same incoming edges as the first.
  if (secondCount == 0 || firstCount != 2 * secondCount ||
      !fromDiagnosticRoot ||
      count({Kind::Function, main}, {Kind::Function, nativeTarget},
            Phase::Executable) == 0 ||
      count({Kind::Function, diagnostic}, {Kind::Class, diagnosticType},
            Phase::Diagnostic) == 0) {
    std::cerr << "A signature demand or diagnostic root edge was lost.\n";
    return 1;
  }
  return 0;
}
