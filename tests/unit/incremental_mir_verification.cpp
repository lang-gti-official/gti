// Whole-program reuse must agree with fresh lowering when callees or cleanup
// paths change.
#include "../../src/compiler/mir_verification_session.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(incremental_mir_verification) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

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
        work.mirRoundBodyReuses ||
        work.mirRoundBodyLowerings !=
            1 + compiled.hir.functionInstances().size() +
                compiled.hir.constructorInstances().size() +
                compiled.hir.destructorInstances().size() +
                compiled.hir.lambdaInstances().size() +
                compiled.hir.classInstances().size() * 2 +
                compiled.hir.threadLocalStorage().size() ||
        !work.mirEndpointBodyReuses || !work.mirDominanceReuses ||
        work.mirLoweringProofReuses) {
      for (const auto &error : compiled.diagnostics)
        std::cerr << error.message << '\n';
      std::cerr << "Expected exactly one lowering per acyclic body and fresh "
                   "final verification.\n";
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
  // Unsigned partial rows cannot be promoted by restoring them alongside
  // a function snapshot, even if nobody visits their associated bodies.
  MirVerificationCache collecting;
  collecting.restoreBoundarySnapshot(cache.boundarySnapshot());
  collecting.restoreVerifiedFunctionSnapshot({});
  if (!collecting.boundarySnapshot().empty())
    return 1;
  mir_detail::VerificationSession checked(&collecting, nullptr);
  auto dom = computeMirDominance(body, &checked);
  if (mir_detail::conflictingExpressionBoundaries(body, {2}, *dom, &checked) ||
      collecting.restoredBoundaryHits() != 0 ||
      collecting.boundarySnapshot().empty())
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

GTI_UNIT_TEST(verified_generic_instances_across_consumers) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto compile = [](bool extra, std::string argument) {
    std::string source =
        extra ? "struct Noise { int x; }; int noise(int n) { return n; }" : "";
    // Changing another consumer's roots renumbers declarations, bindings,
    // concrete method owners and calls. Keep the library's source fixed.
    source.resize(96, ' ');
    source += "struct Box<T> { int number; Box(int n) : number(n) {} "
              "int get() { return this.number; } }; "
              "int read<T>(Box<T>& b) { int value = b.get(); return value; } "
              "int main() { ";
    if (extra)
      source += "int unused = noise(0); Box<bool> other{1}; int first = "
                "read<bool>(other); ";
    source += "Box<" + argument + "> b{6}; return read<" + argument + ">(b); }";
    return Frontend().analyze("consumer.gti", source);
  };
  const auto original = compile(false, "int");
  const auto reordered = compile(true, "int");
  const auto different = compile(false, "uint32_t");
  const auto check = [](const FrontendResult &compiled,
                        MirVerificationCache &cache) {
    if (!compiled.mirValid || !compiled.diagnostics.empty()) {
      for (const auto &d : compiled.diagnostics)
        std::cerr << d.message << '\n';
      return false;
    }
    mir_detail::VerificationSession session(&cache, nullptr);
    session.prepareFunctionIdentities(compiled.hir, compiled.sourceGraph,
                                      compiled.semantics,
                                      compiled.failureMetadata);
    for (const auto &instance : compiled.hir.functionInstances()) {
      if (!instance.source || instance.source->name().lexeme != "read" ||
          instance.typeArguments.size() != 1 ||
          instance.typeArguments.front() == SemanticType::Bool)
        continue;
      const auto *fn = compiled.mir.findFunctionInstance(instance.id);
      return fn &&
             verifyMirBody(fn->body, fn->id, &session, &compiled.mir).valid();
    }
    return false;
  };
  MirVerificationCache cold;
  cold.restoreVerifiedFunctionSnapshot({});
  if (!check(original, cold) || cold.verifiedFunctionSnapshot().empty())
    return 1;
  MirVerificationCache warm;
  warm.importVerifiedFunctionSnapshot(cold.verifiedFunctionSnapshot());
  if (!check(reordered, warm) || warm.restoredFunctionHits() != 1 ||
      warm.restoredFunctionLoanHits() != 1) {
    std::cerr
        << "Equivalent generic reader missed its structural or loan receipt.\n";
    return 1;
  }
  MirVerificationCache changed;
  changed.importVerifiedFunctionSnapshot(cold.verifiedFunctionSnapshot());
  return check(different, changed) && !changed.restoredFunctionHits() &&
                 !changed.restoredFunctionLoanHits()
             ? 0
             : 1;
}

// Neither phantom type arguments nor unused value arguments appear in the
// executable signature. Both still select distinct checked definitions.
GTI_UNIT_TEST(verified_unused_generic_arguments) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto check = [](std::string arguments, MirVerificationCache &cache) {
    const auto compiled = Frontend().analyze(
        "unused.gti", "int read<T, uint64_t N>(int n) { return n; } "
                      "int main() { return read<" +
                          arguments + ">(5); }");
    if (!compiled.mirValid || !compiled.diagnostics.empty()) {
      for (const auto &d : compiled.diagnostics)
        std::cerr << d.message << '\n';
      return false;
    }
    mir_detail::VerificationSession session(&cache, nullptr);
    session.prepareFunctionIdentities(compiled.hir, compiled.sourceGraph,
                                      compiled.semantics,
                                      compiled.failureMetadata);
    for (const auto &instance : compiled.hir.functionInstances()) {
      if (!instance.source || instance.source->name().lexeme != "read")
        continue;
      const auto *fn = compiled.mir.findFunctionInstance(instance.id);
      return fn &&
             verifyMirBody(fn->body, fn->id, &session, &compiled.mir).valid();
    }
    return false;
  };
  MirVerificationCache original;
  original.restoreVerifiedFunctionSnapshot({});
  if (!check("int, 4", original) || original.verifiedFunctionSnapshot().empty())
    return 1;
  for (std::string_view args : {"int, 4", "int, 5", "bool, 4"}) {
    MirVerificationCache next;
    next.importVerifiedFunctionSnapshot(original.verifiedFunctionSnapshot());
    const unsigned expected = args == "int, 4" ? 1u : 0u;
    if (!check(std::string(args), next) ||
        next.restoredFunctionHits() != expected ||
        next.restoredFunctionLoanHits() != expected) {
      std::cerr << "Unexpected receipt selection for read<" << args << ">.\n";
      return 1;
    }
  }
  return 0;
}

GTI_UNIT_TEST(restored_mir_function_checks_snapshot_identity) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto compile = [] {
    return Frontend().analyze("snapshot.gti",
                              "int main() { int n = 4; return n; }");
  };
  const auto original = compile();
  const auto edited = compile();
  if (!original.mirValid || !edited.mirValid)
    return 1;
  const auto &functions = original.mir.functionInstances();
  for (const auto &originalFn : functions) {
    const auto *currentFn = edited.mir.findFunctionInstance(originalFn.id);
    if (!currentFn || currentFn->body.places.empty())
      continue;
    auto body = currentFn->body;
    auto keyed =
        std::find_if(body.places.begin(), body.places.end(),
                     [](const auto &place) { return place.key.has_value(); });
    if (keyed == body.places.end())
      continue;
    if (!body.placeDomain.snapshot ||
        body.placeDomain.snapshot == originalFn.body.placeDomain.snapshot)
      return 1;
    MirVerificationCache first;
    first.restoreVerifiedFunctionSnapshot({});
    mir_detail::VerificationSession cold(&first, nullptr);
    cold.prepareFunctionIdentities(original.hir, original.sourceGraph,
                                   original.semantics,
                                   original.failureMetadata);
    if (!verifyMirBody(originalFn.body, originalFn.id, &cold, &original.mir)
             .valid())
      return 1;
    MirVerificationCache next;
    next.restoreVerifiedFunctionSnapshot(first.verifiedFunctionSnapshot());
    mir_detail::VerificationSession warm(&next, nullptr);
    warm.prepareFunctionIdentities(edited.hir, edited.sourceGraph,
                                   edited.semantics, edited.failureMetadata);
    if (!verifyMirBody(body, currentFn->id, &warm, &edited.mir).valid() ||
        next.restoredFunctionHits() != 1 ||
        next.restoredFunctionLoanHits() != 1)
      return 1;
    // The new analysis owns every place. A key left in the old analysis
    // breaks that relationship and must go through the rejecting verifier.
    keyed->key->domain.snapshot = originalFn.body.placeDomain.snapshot;
    return verifyMirBody(body, currentFn->id, &warm, &edited.mir).valid() ? 1
                                                                          : 0;
  }
  return 1;
}

GTI_UNIT_TEST(restored_mir_function_checks_current_cleanup) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto result = Frontend().analyze(
      "cleanup.gti", "struct Owner { Owner() {} ~Owner() {} }; "
                     "int main() { Owner live{}; return 1; }");
  if (!result.mirValid || !result.diagnostics.empty())
    return 1;
  for (const auto &fn : result.mir.functionInstances()) {
    if (fn.body.dropObligations.empty())
      continue;
    MirVerificationCache first;
    first.restoreVerifiedFunctionSnapshot({});
    mir_detail::VerificationSession cold(&first, nullptr);
    if (!verifyMirBody(fn.body, fn.id, &cold, &result.mir).valid())
      return 1;
    auto snapshot = first.verifiedFunctionSnapshot();
    if (snapshot.empty())
      return 1;
    MirVerificationCache next;
    next.restoreVerifiedFunctionSnapshot(snapshot);
    mir_detail::VerificationSession warm(&next, nullptr);
    if (!verifyMirBody(fn.body, fn.id, &warm, &result.mir).valid() ||
        next.restoredFunctionHits() != 1)
      return 1;
    // Leave every declaration, instruction and edge alone. Discard only the
    // verified cleanup inventory. A receipt from the original body must miss.
    auto damaged = fn.body;
    damaged.dropObligations.clear();
    return verifyMirBody(damaged, fn.id, &warm, &result.mir).valid() ||
                   next.restoredFunctionHits() != 1
               ? 1
               : 0;
  }
  return 1;
}

GTI_UNIT_TEST(restored_mir_function_source_labels) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto compile = [](std::string first) {
    first.resize(64, ' '); // Keep the target's source spans fixed.
    return Frontend().analyze(
        "labels.gti", first + " int id(int n) { return n; }"
                              " int target(int n) { return id(n); }"
                              " int main() { return target(first(3)); }");
  };
  const auto original = compile("int first(int n) { return n; }");
  const auto edited =
      compile("int first(int n) { if (n > 0) { return n; } return n; }");
  if (!original.mirValid || !edited.mirValid)
    return 1;
  for (const auto &instance : original.hir.functionInstances()) {
    if (!instance.source || instance.source->name().lexeme != "target")
      continue;
    const auto *old = original.mir.findFunctionInstance(instance.id);
    const auto *current = edited.mir.findFunctionInstance(instance.id);
    if (!old || !current || old->body.values.empty() ||
        current->body.values.empty() || old->body.fullExpressions.empty() ||
        current->body.fullExpressions.empty() ||
        old->body.values.front().sourceValue ==
            current->body.values.front().sourceValue ||
        old->body.fullExpressions.front().statement ==
            current->body.fullExpressions.front().statement)
      return 1;

    MirVerificationCache producer;
    producer.restoreVerifiedFunctionSnapshot({});
    mir_detail::VerificationSession cold(&producer, nullptr);
    if (!verifyMirBody(old->body, old->id, &cold, &original.mir).valid())
      return 1;
    MirVerificationCache restored;
    restored.restoreVerifiedFunctionSnapshot(
        producer.verifiedFunctionSnapshot());
    mir_detail::VerificationSession warm(&restored, nullptr);
    if (!verifyMirBody(current->body, current->id, &warm, &edited.mir)
             .valid() ||
        restored.restoredFunctionHits() != 1 ||
        restored.restoredFunctionLoanHits() != 1)
      return 1;

    // An independent offset on one use must never certify a staged argument
    // for a different invocation, even with unchanged CFG and callee.
    auto damaged = current->body;
    for (auto &block : damaged.blocks) {
      for (auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::CallInput ||
            !instruction.callSite)
          continue;
        instruction.callSite += 37;
        const auto fresh =
            verifyMirBody(damaged, current->id, nullptr, &edited.mir);
        const auto reused =
            verifyMirBody(damaged, current->id, &warm, &edited.mir);
        return fresh.valid() || reused.valid() ||
               fresh.errors.front().message != reused.errors.front().message;
      }
    }
  }
  return 1;
}
