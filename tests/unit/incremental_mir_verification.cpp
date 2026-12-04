// Whole-program reuse must agree with fresh lowering when callees or cleanup
// paths change.
#include "../../src/compiler/mir_carrier_flow.h"
#include "../../src/compiler/mir_verification_session.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(incremental_mir_verification) {
  using namespace lang;
  FrontendWorkMetrics work;
  FrontendOptions options;
  options.workMetrics = &work;
  options.mirVerificationCache = std::make_shared<MirVerificationCache>();
  // The same caller and middle function reach a newly fallible leaf. Check
  // the complete MIR (including loan ends, invoke edges and all summaries)
  // against cold lowering of the very same concrete HIR on every revision.
  for (const auto &leaf : {"return n;", "return 18 / n;", "return n;"}) {
    const auto source =
        std::string("int leaf(int n) { ") + leaf +
        " } int middle(int n) { return leaf(n); } "
        "struct Owner { int value; Owner(int n) : value(middle(n)) {} "
        "~Owner() { int seen = middle(this.value); } }; "
        "int main() { Owner local{3}; return local.value; }";
    const auto compiled = Frontend(options).analyze("reuse.gti", source);
    if (!compiled.mirValid || !compiled.diagnostics.empty() ||
        !work.mirRoundBodyReuses || !work.mirRoundBodyLowerings ||
        !work.mirDominanceReuses) {
      for (const auto &error : compiled.diagnostics)
        std::cerr << error.message << '\n';
      std::cerr
          << "Expected fully verified MIR with both fresh and reused bodies.\n";
      return 1;
    }
    bool checkedCaller = false;
    for (const auto &instance : compiled.hir.functionInstances()) {
      if (!instance.source || instance.source->name().lexeme != "middle")
        continue;
      checkedCaller = true;
      const auto *caller = compiled.mir.findFunctionInstance(instance.id);
      if (!caller || caller->mayRaiseDefinedFailure !=
                         (std::string_view(leaf) == "return 18 / n;")) {
        std::cerr << "Changed leaf effect did not reach middle: " << leaf
                  << '\n';
        return 1;
      }
    }
    if (!checkedCaller || compiled.mir.constructorInstances().empty() ||
        compiled.mir.destructorInstances().empty())
      return 1;
    auto fresh = MirLowerer().lower(compiled.hir, compiled.failureMetadata);
    if (!fresh.valid() || !(fresh.program == compiled.mir)) {
      std::cerr << "Reused lowering differs from the clean fixed point after: "
                << leaf << '\n';
      return 1;
    }
  }
  return 0;
}

GTI_UNIT_TEST(incremental_mir_boundary_inputs) {
  using namespace lang;
  MirVerificationCache cache;
  FrontendWorkMetrics work;
  mir_detail::VerificationSession session(&cache, &work);
  MirBody body;
  body.entry = 1;
  body.fullExpressions = {{.id = 1, .roots = {7}}};
  body.blocks = {
      {.id = 1,
       .terminator = {.kind = MirTerminatorKind::Branch,
                      .target = 2,
                      .elseTarget = 3}},
      {.id = 2,
       .instructions = {{.id = 1, .fullExpressionEnd = 1}},
       .terminator = {.kind = MirTerminatorKind::Goto, .target = 3}},
      {.id = 3,
       .instructions = {{.id = 2, .hirValue = 7},
                        {.id = 3, .fullExpressionEnd = 1}},
       .terminator = {.kind = MirTerminatorKind::Return}},
  };
  const auto conflict = [&]() {
    auto dom = computeMirDominance(body, &session);
    return mir_detail::conflictingExpressionBoundaries(body, {2}, *dom,
                                                       &session);
  };
  if (conflict() || conflict() || work.mirBoundaryReuses != 1)
    return 1;
  // Only the same verified input survives a process boundary.
  MirVerificationCache restored;
  restored.restoreBoundarySnapshot(cache.boundarySnapshot());
  mir_detail::VerificationSession warm(&restored, nullptr);
  const auto restoredConflict = [&]() {
    auto dom = computeMirDominance(body, &warm);
    return mir_detail::conflictingExpressionBoundaries(body, {2}, *dom, &warm);
  };
  if (restoredConflict() || restored.restoredBoundaryHits() != 1)
    return 1;
  // Identical edges and markers. Moving the restart to after the marker
  // makes both markers reachable in one evaluation.
  std::swap(body.blocks[2].instructions[0], body.blocks[2].instructions[1]);
  if (conflict() != std::pair<MirBlockId, MirInstructionId>{3, 3} ||
      work.mirBoundaryReuses != 1 || !restoredConflict() ||
      restored.restoredBoundaryHits() != 1)
    return 1;
  // Now it is the edge alone that makes the two markers exclusive.
  body.blocks[1].terminator = {.kind = MirTerminatorKind::Return};
  if (conflict() || conflict() || work.mirBoundaryReuses != 2)
    return 1;
  body.blocks[1].terminator = {.kind = MirTerminatorKind::Goto, .target = 3};
  if (!conflict())
    return 1;
  // A malformed target can never hit a previously verified dominance tree.
  body.blocks[1].terminator.target = 12;
  return computeMirDominance(body, &session) ? 1 : 0;
}

GTI_UNIT_TEST(incremental_branch_join_inputs) {
  using namespace lang;
  // Include a loop backedge and two paths around each join. Compare the
  // projected fixed point with the full ownership analysis, cold and warm.
  std::string source = "int step(int v) { return v + 1; } int scan(int n) { "
                       "mut int v=0; while(v<n) {";
  for (unsigned i = 0; i < 20; ++i)
    source += "if (v == " + std::to_string(i) + ") v=step(v);";
  source += "v=step(v); } return v; } int main(){return scan(3);}";
  auto compiled = Frontend().analyze("flow.gti", source);
  if (!compiled.mirValid || !compiled.diagnostics.empty())
    return 1;
  for (const auto &function : compiled.mir.functionInstances()) {
    const auto &body = function.body;
    if (body.blocks.size() < 32)
      continue;
    const auto all = deriveMirCarrierFlow(body, nullptr, true);
    if (all.entryRoots.empty())
      return 1;
    MirVerificationCache cold;
    const auto probe = [&](MirVerificationCache &cache) {
      mir_detail::VerificationSession session(&cache, nullptr);
      for (const auto &[block, expected] : all.entryRoots) {
        if (mirCarrierJoinRoots(body, nullptr, nullptr, block, &session) !=
            expected)
          return false;
      }
      return true;
    };
    if (!probe(cold))
      return 1;
    auto bytes = cold.livenessSnapshot();
    if (bytes.size() < 12)
      return 1;
    MirVerificationCache warm;
    warm.restoreLivenessSnapshot(bytes);
    if (!probe(warm) || !warm.restoredLivenessHits())
      return 1;
    // Damage the first block's row length with the shape still intact.
    const auto u8 = [&](unsigned i) {
      return static_cast<unsigned char>(bytes[i]);
    };
    const std::size_t keySize = u8(0) | unsigned(u8(1)) << 8 |
                                unsigned(u8(2)) << 16 | unsigned(u8(3)) << 24;
    const auto row = 8 + 4 * keySize;
    if (row + 4 > bytes.size())
      return 1;
    bytes.replace(row, 4, 4, static_cast<char>(255));
    MirVerificationCache corrupt;
    corrupt.restoreLivenessSnapshot(bytes);
    return probe(corrupt) && !corrupt.restoredLivenessHits() ? 0 : 1;
  }
  return 1;
}
