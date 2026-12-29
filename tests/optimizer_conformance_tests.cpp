#include "gti/frontend.h"
#include "gti/mir_effects.h"
#include "gti/mir_printer.h"
#include "gti/optimization/coverage.h"
#include "gti/optimization/pass.h"
#include "gti/optimizer.h"
#include "native_check_test_support.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace {
int failures = 0;
void expect(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

template <typename Enum> void census(Enum last) {
  for (int index = 0; index <= static_cast<int>(last); ++index) {
    // Code 14 is the reserved cleanup emergency envelope, not an outcome.
    if constexpr (std::is_same_v<Enum, lang::DefinedFailureCode>) {
      if (index == 14)
        continue;
    }
    const auto coverage = lang::optimizationCoverage(static_cast<Enum>(index));
    expect(coverage.classified() && !coverage.consumer.empty(),
           "every vocabulary member must identify a consumer or barrier");
  }
  expect(!lang::optimizationCoverage(static_cast<Enum>(255)).classified(),
         "unknown vocabulary must fail closed");
}

void testCensus() {
  using namespace lang;
  census(static_cast<MirInstructionKind>(
      static_cast<int>(MirInstructionKind::Count) - 1));
  census(MirOperation::PostDecrement);
  census(
      static_cast<IntrinsicKind>(static_cast<int>(IntrinsicKind::Count) - 1));
  expect(optimizationCoverage(IntrinsicKind::SourceExpressionText).handling ==
             MirOptimizationHandling::NotApplicable,
         "written metadata has no executable optimizer operation");
  census(MirTerminatorKind::TerminateCleanupFailure);
  census(MirProjectionKind::Base);
  census(MirPlaceRootKind::Loan);
  census(MirBodyKind::HostedStartup);
  census(MirOperandKind::Loan);
  census(MirLifecycleEventKind::Drop);
  census(DefinedFailureCode::InvalidContainerArgument);
  census(DefinedFailureDetail::SharedOwner);
  census(FailurePropagationKind::Destructor);
  census(SynchronizationOperationKind::ConditionNotify);
  census(AtomicMemoryOrder::SequentiallyConsistent);
  census(UnsafeOperationKind::ObjectLifetime);
  census(MirAnalysisKind::SparseConstants);
  census(MirTransformKind::DevirtualizeCall);
  census(MirTransformProofKind::ExactParameterReceiver);
  census(MirSafetyCheckFamily::ArithmeticDomain);
  expect(
      !optimizationCoverage(static_cast<DefinedFailureCode>(14)).classified(),
      "reserved cleanup failure envelope is not a local outcome");

  for (const auto effect :
       {effects(static_cast<MirInstructionKind>(255)),
        effects(static_cast<MirOperation>(255)),
        effects(static_cast<IntrinsicKind>(255)),
        effects(static_cast<SynchronizationOperationKind>(255))}) {
    expect(effect.mayTrap && effect.writesUnknownMemory &&
               effect.maySynchronize && effect.dropsValue &&
               effect.movesValue && effect.startsLoan && !effect.speculatable &&
               !effect.removableWhenUnused,
           "unknown effects retain every relevant optimization barrier");
  }
}

lang::MirBodyAddress functionAddress(const lang::FrontendResult &frontend,
                                     std::string_view name) {
  for (const auto &function : frontend.hir.functionInstances()) {
    if (function.source != nullptr && function.source->name().lexeme == name)
      return {lang::MirBodyKind::Function, function.id};
  }
  expect(false, "fixture function must exist");
  return {};
}

void testUnknownVocabulary(const lang::FrontendResult &frontend) {
  using namespace lang;
  const auto address = functionAddress(frontend, "constant");
  const std::vector<std::function<void(MirBody &)>> mutations = {
      [](MirBody &body) { body.kind = static_cast<MirBodyKind>(255); },
      [](MirBody &body) {
        body.blocks.front().terminator.kind =
            static_cast<MirTerminatorKind>(255);
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().kind =
            static_cast<MirInstructionKind>(255);
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().operation =
            static_cast<MirOperation>(255);
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().intrinsic =
            static_cast<IntrinsicKind>(255);
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().unsafeOperation =
            static_cast<UnsafeOperationKind>(255);
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().synchronization.kind =
            static_cast<SynchronizationOperationKind>(255);
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().synchronization.order =
            static_cast<AtomicMemoryOrder>(255);
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().operands.push_back(
            {.kind = static_cast<MirOperandKind>(255)});
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().lifecycle.push_back(
            {.kind = static_cast<MirLifecycleEventKind>(255)});
      },
      [](MirBody &body) {
        body.blocks.front().instructions.front().definedFailure.propagation =
            static_cast<FailurePropagationKind>(255);
      },
      [](MirBody &body) {
        body.blocks.front()
            .instructions.front()
            .definedFailure.localOrigins.push_back(
                {.outcomes = {{static_cast<DefinedFailureCode>(255),
                               DefinedFailureDetail::Addition}}});
      },
      [](MirBody &body) {
        body.blocks.front()
            .instructions.front()
            .definedFailure.localOrigins.push_back(
                {.outcomes = {{DefinedFailureCode::IntegerOverflow,
                               static_cast<DefinedFailureDetail>(255)}}});
      },
      [](MirBody &body) {
        body.places.push_back({.root = static_cast<MirPlaceRootKind>(255)});
      },
      [](MirBody &body) {
        body.places.push_back(
            {.projections = {{.kind = static_cast<MirProjectionKind>(255)}}});
      },
  };
  for (const auto &mutate : mutations) {
    MirProgram program = frontend.mir;
    MirBody *body = findMirBody(program, address);
    if (body == nullptr || body->blocks.front().instructions.empty()) {
      expect(false, "constant fixture must contain an instruction");
      return;
    }
    mutate(*body);
    expect(!verifyMirBody(*body).valid() &&
               !gti_test::verifyMirProgram(program).valid(),
           "unknown family cannot enter verified MIR/backend input");
    expect(!computeMirDominance(*body) &&
               !analyzeMirSccp(program, address).complete &&
               !analyzeMirClosedCallSafetyChecks(program).converged,
           "unknown families cannot seed dominance, sparse or range proofs");
    MirBodyAnalysisManager analyses;
    expect(analyses.cfg(program, address) == nullptr,
           "unknown terminators cannot be mistaken for CFG exits");
    expect(
        !gti_test::verifyMirOptimizationCoherence(program, program, {}).valid(),
        "identity replay must still reject unknown vocabulary");
    auto result = OptimizationPipeline().run({.hir = frontend.hir,
                                              .mir = program,
                                              .level = OptimizationLevel::O2,
                                              .options = {.verifyMir = false}});
    expect(
        !result.valid() && result.report.transformations.empty() &&
            result.report.passes.empty(),
        "disabling optional verification cannot bypass vocabulary admission");
  }

  MirPlace left{.id = 1,
                .root = MirPlaceRootKind::Binding,
                .binding = 1,
                .projections = {{.kind = static_cast<MirProjectionKind>(255)}}};
  MirPlace right{.id = 2, .root = MirPlaceRootKind::Binding, .binding = 2};
  expect(mirPlaceRelation(frontend.mir, left, right) ==
                 MirAliasRelation::MayAlias &&
             mirPlaceRelation(frontend.mir, left, left) ==
                 MirAliasRelation::MayAlias,
         "unknown projections never establish disjoint or exact alias facts");
}

void testPreservation(const lang::FrontendResult &frontend) {
  using namespace lang;
  const auto unknown = static_cast<MirAnalysisKind>(255);
  expect(
      !MirPreservedAnalyses::all().preserves(unknown) &&
          !MirPreservedAnalyses::only({unknown}).preserves(unknown) &&
          !MirPreservedAnalyses::all().preserves(MirAnalysisKind::Count),
      "unknown preservation queries fail closed without oversized bit shifts");
  const auto address = functionAddress(frontend, "constant");
  MirBodyAnalysisManager analyses;
  expect(analyses.safetyChecks(frontend.mir, address) != nullptr,
         "populate local and closed-call safety caches");
  const auto invalidated = analyses.invalidate(
      address, MirPreservedAnalyses::only({MirAnalysisKind::ClosedCallSafety}));
  expect(std::find(invalidated.begin(), invalidated.end(),
                   name(MirAnalysisKind::SafetyChecks)) != invalidated.end(),
         "preserving closed-call results must not implicitly preserve a local "
         "safety cache");
  expect(std::find(invalidated.begin(), invalidated.end(),
                   name(MirAnalysisKind::ClosedCallSafety)) ==
             invalidated.end(),
         "explicitly preserved closed-call cache remains preserved");
}

void testComputeEffects(const lang::FrontendResult &frontend) {
  using namespace lang;
  const auto address = functionAddress(frontend, "guarded_array");
  const auto localProofs = [&](const MirProgram &program) {
    return analyzeMirSafetyChecks(program, address,
                                  analyzeMirPlaceAliasEscape(program, address));
  };
  const auto bounds = [](const MirSafetyAnalysis &analysis) {
    return std::count_if(analysis.proofs.begin(), analysis.proofs.end(),
                         [](const MirSafetyProof &proof) {
                           return proof.discharge.family ==
                                  MirSafetyCheckFamily::Bounds;
                         });
  };
  expect(bounds(localProofs(frontend.mir)) != 0,
         "baseline place facts must prove the later array read");
  MirProgram changed = frontend.mir;
  MirBody *body = findMirBody(changed, address);
  bool mutated = false;
  for (auto &block : body->blocks) {
    for (auto &instruction : block.instructions) {
      if (instruction.kind == MirInstructionKind::Compute &&
          instruction.literal &&
          std::get_if<bool>(&*instruction.literal) != nullptr) {
        // Model a future Compute family carrying a newly classified memory
        // effect. Direct range analysis must honor the effects rather than
        // trusting the Compute tag or requiring a matching transfer function.
        instruction.rawMemoryAccess = true;
        mutated = true;
      }
    }
  }
  expect(mutated && bounds(localProofs(changed)) == 0,
         "effectful Compute is a memory barrier even before scalar "
         "interpretation");
}

void testOwnedPassiveConstructionProfile() {
  using namespace lang;
  const auto stdlib =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const auto frontend =
      Frontend().analyze("optimizer-owned-passive.gti", R"(
import std.memory;
struct Item { int value; Item(int value) : value(value) {} };
int main() {
  mut std::uninitialized<int> default_slot{};
  mut std::uninitialized<int> scalar_slot{};
  mut std::uninitialized<Item> record_slot{};
  unsafe {
    [[discard]] std::construct_owned_at(default_slot.data(), default_slot);
    std::initialize_owned_at(scalar_slot.data(), scalar_slot, 7);
    std::initialize_owned_at(record_slot.data(), record_slot, Item(9));
    std::destroy_at(record_slot.data());
    std::destroy_at(scalar_slot.data());
    std::destroy_at(default_slot.data());
  }
  return 0;
}
)",
                         {stdlib / "prelude.gti"}, {}, {stdlib});
  expect(frontend.canGenerateCode(),
         "owned passive construction fixture lowers");
  if (!frontend.canGenerateCode())
    return;
  std::size_t defaults = 0, scalarValues = 0, recordValues = 0;
  for (const auto address : enumerateMirBodyAddresses(frontend.mir))
    for (const auto &block : findMirBody(frontend.mir, address)->blocks)
      for (const auto &instruction : block.instructions) {
        const bool initialize =
            instruction.intrinsic == IntrinsicKind::ObjectInitializeOwned;
        if ((!initialize &&
             instruction.intrinsic != IntrinsicKind::ObjectConstructOwned) ||
            !isMirStructuralFinalAddressConstruction(frontend.mir, instruction))
          continue;
        if (!initialize)
          ++defaults;
        else if (instruction.operands.back().type.kind == SemanticType::Class)
          ++recordValues;
        else
          ++scalarValues;
        auto malformed = instruction;
        malformed.operands[1].type.referenceAccess = AccessMode::ReadOnly;
        malformed.parameterTypes[1] = malformed.operands[1].type;
        expect(
            !isMirStructuralFinalAddressConstruction(frontend.mir, malformed),
            "a read-only owner is not a writable placement witness");
        malformed = instruction;
        malformed.parameterTypes[1].referenceAccess = AccessMode::ReadOnly;
        expect(
            !isMirStructuralFinalAddressConstruction(frontend.mir, malformed),
            "an owner signature mismatch cannot acquire a passive profile");
        malformed = instruction;
        malformed.operands.erase(malformed.operands.begin() + 1);
        malformed.parameterTypes.erase(malformed.parameterTypes.begin() + 1);
        expect(
            !isMirStructuralFinalAddressConstruction(frontend.mir, malformed),
            "omitting the owner cannot shift a payload into its place");
        malformed = instruction;
        malformed.lifecycle.push_back({.kind = MirLifecycleEventKind::Replace});
        expect(
            !isMirStructuralFinalAddressConstruction(frontend.mir, malformed),
            "replacement cannot claim the vacant-storage profile");
      }
  expect(defaults && scalarValues && recordValues,
         "profiles cover default, scalar-value and generated record "
         "initialization");
}

void testInPlaceConstructorEffects() {
  using namespace lang;
  const auto stdlib =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const auto frontend =
      Frontend().analyze("optimizer-in-place-constructor.gti", R"(
import std.string;
import std.vector;
import std.memory;
class Item {
  std::string text;
public:
  Item() : text(std::string("resource")) {}
};
int main() {
  std::vector<Item> values{std::size_t(2)};
  mut std::uninitialized<Item> slot{};
  unsafe {
    [[discard]] std::construct_at(slot.data());
    std::destroy_at(slot.data());
  }
  return 0;
}
)",
                         {stdlib / "prelude.gti"}, {}, {stdlib});
  expect(frontend.canGenerateCode(),
         "in-place constructor effect fixture must have verified MIR");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    for (const auto &issue : gti_test::verifyMirProgram(frontend).errors)
      std::cerr << "MIR owner " << issue.owner << " block " << issue.block
                << " instruction " << issue.instruction << ": " << issue.message
                << '\n';
    return;
  }

  std::size_t checked = 0, checkedOwned = 0;
  for (const auto address : enumerateMirBodyAddresses(frontend.mir)) {
    const auto &ownerBody = *findMirBody(frontend.mir, address);
    for (const auto &block : ownerBody.blocks) {
      for (const auto &instruction : block.instructions) {
        const bool owned =
            instruction.intrinsic == IntrinsicKind::ObjectConstructOwned;
        if ((!owned &&
             instruction.intrinsic != IntrinsicKind::ObjectConstruct) ||
            !instruction.constructorTarget ||
            instruction.operands.size() != (owned ? 2u : 1u))
          continue;
        if (owned)
          ++checkedOwned;
        else
          ++checked;
        const auto *target = frontend.mir.findConstructorInstance(
            *instruction.constructorTarget);
        const auto traits = effects(frontend.mir, instruction);
        const auto summary =
            exactMirInvocationSummary(frontend.mir, ownerBody, instruction);
        expect(target != nullptr && target->effectSummary.traits.allocates,
               "the selected user constructor must contribute allocation");
        expect(traits.allocates && traits.writesUnknownMemory &&
                   traits.initializesValue && traits.invokesRuntime &&
                   traits.invokesUserCode && !traits.removableWhenUnused &&
                   !traits.reorderable,
               "exact instruction effects combine construction and storage");
        const MirEffectSummary *caller =
            address.kind == MirBodyKind::Function
                ? &frontend.mir.findFunctionInstance(address.owner)
                       ->effectSummary
            : address.kind == MirBodyKind::Constructor
                ? &frontend.mir.findConstructorInstance(address.owner)
                       ->effectSummary
                : nullptr;
        expect(caller && caller->traits.allocates &&
                   caller->traits.writesUnknownMemory &&
                   caller->traits.initializesValue,
               "caller fixed-point summary retains both effect families");
        expect(summary && target && target->parameterTypes.empty() &&
                   *summary == target->effectSummary,
               "exact placement-construction query retains the selected "
               "zero-argument "
               "constructor summary, not a private storage parameter");

        MirProgram changed = frontend.mir;
        auto *body = findMirBody(changed, address);
        MirInstruction *lostTarget = nullptr;
        if (body != nullptr) {
          for (auto &candidateBlock : body->blocks) {
            for (auto &candidate : candidateBlock.instructions) {
              if (candidate.id == instruction.id)
                lostTarget = &candidate;
            }
          }
        }
        expect(lostTarget != nullptr,
               "copied placement instruction must exist");
        if (lostTarget == nullptr)
          continue;
        lostTarget->constructorTarget.reset();
        expect(!exactMirInvocationSummary(changed, *body, *lostTarget) &&
                   effects(changed, *lostTarget).writesUnknownMemory &&
                   effects(changed, *lostTarget).initializesValue,
               "a missing selected target cannot become a pure call");
      }
    }
  }
  expect(checked != 0 && checkedOwned != 0,
         "fixture exercises both raw and owner-aware selected construction");
  for (const auto level :
       {OptimizationLevel::O0, OptimizationLevel::O2, OptimizationLevel::O3}) {
    const auto optimized = OptimizationPipeline().run(
        {.hir = frontend.hir,
         .mir = frontend.mir,
         .level = level,
         .nativeProof = frontend.nativeRegionProof()});
    expect(optimized.valid() && gti_test::verifyMirOptimizationCoherence(
                                    frontend.mir, optimized.mir,
                                    optimized.report.transformations)
                                    .valid(),
           "in-place constructor effects survive independent optimizer replay");
  }
}

void testCallableBodySignatures() {
  using namespace lang;
  const auto frontend = Frontend().analyze("mir-callable-signatures.gti", R"(
struct Item { Item() {} ~Item() {} };
int main() {
  Item item{};
  auto action = []() -> int { return 1; };
  return action();
}
)");
  expect(frontend.canGenerateCode(),
         "callable signature fixture must have verified MIR");
  if (!frontend.canGenerateCode())
    return;
  std::vector<MirBodyKind> checked;
  for (const auto address : enumerateMirBodyAddresses(frontend.mir)) {
    if (address.kind != MirBodyKind::Function &&
        address.kind != MirBodyKind::Constructor &&
        address.kind != MirBodyKind::Destructor &&
        address.kind != MirBodyKind::Lambda)
      continue;
    checked.push_back(address.kind);
    for (const bool changeReturn : {false, true}) {
      MirProgram changed = frontend.mir;
      auto *body = findMirBody(changed, address);
      expect(body != nullptr, "copied callable body must exist");
      if (body == nullptr)
        continue;
      if (changeReturn)
        body->returnType = body->returnType == SemanticType::Bool
                               ? SemanticType::Int32
                               : SemanticType::Bool;
      else
        body->kind = MirBodyKind::Module;
      const auto verification = gti_test::verifyMirProgram(changed);
      expect(!verification.valid() &&
                 std::any_of(verification.errors.begin(),
                             verification.errors.end(),
                             [](const auto &error) {
                               return error.message ==
                                      "callable body kind or return type does "
                                      "not match its instance signature";
                             }),
             "every callable body must retain its declared kind and result");
    }
  }
  for (const auto kind : {MirBodyKind::Function, MirBodyKind::Constructor,
                          MirBodyKind::Destructor, MirBodyKind::Lambda})
    expect(std::find(checked.begin(), checked.end(), kind) != checked.end(),
           "fixture must exercise each callable body family");
}

void testKnownBarriers(const lang::FrontendResult &frontend) {
  using namespace lang;
  const auto *mainBody =
      findMirBody(frontend.mir, functionAddress(frontend, "main"));
  bool checkedExactCall = false;
  for (const auto &block : mainBody->blocks) {
    for (const auto &instruction : block.instructions) {
      if (instruction.kind == MirInstructionKind::Call &&
          exactMirInvocationSummary(frontend.mir, *mainBody, instruction)) {
        const auto reason =
            mirOptimizationBarrierReason(frontend.mir, instruction, mainBody);
        expect(reason.find("without a closed effect summary") ==
                   std::string::npos,
               "known exact calls must not be misreported as unknown calls");
        checkedExactCall = true;
      }
    }
  }
  expect(checkedExactCall, "fixture must exercise a known exact call");
  const auto baseline = MirPrinter().print(frontend.mir);
  const auto o0 =
      OptimizationPipeline().run({.hir = frontend.hir,
                                  .mir = frontend.mir,
                                  .level = OptimizationLevel::O0,
                                  .nativeProof = frontend.nativeRegionProof()});
  expect(o0.valid() && o0.report.passes.empty() &&
             o0.report.transformations.empty() &&
             MirPrinter().print(o0.mir) == baseline,
         "O0 remains transformation-free and structurally identical");
  for (const auto level : {OptimizationLevel::O2, OptimizationLevel::O3}) {
    const auto optimized = OptimizationPipeline().run(
        {.hir = frontend.hir,
         .mir = frontend.mir,
         .level = level,
         .nativeProof = frontend.nativeRegionProof()});
    expect(optimized.valid() && gti_test::verifyMirOptimizationCoherence(
                                    frontend.mir, optimized.mir,
                                    optimized.report.transformations)
                                    .valid(),
           "supported proofs independently replay beside conservative "
           "user-type barriers");
    const auto address = functionAddress(frontend, "opaque_boundary");
    const auto *body = findMirBody(optimized.mir, address);
    expect(body != nullptr, "opaque user-type fixture body remains present");
    if (body != nullptr) {
      std::size_t calls = 0;
      std::size_t discharged = 0;
      for (const auto &block : body->blocks) {
        for (const auto &instruction : block.instructions) {
          if (instruction.kind == MirInstructionKind::Call)
            ++calls;
          discharged += instruction.safetyDischarges.size();
        }
      }
      expect(calls != 0 && discharged == 0,
             "native boundary on unrelated user record retains calls and "
             "unproved checks");
    }
    const std::string remarks =
        formatOptimizationRemarks(optimized.report, "test");
    expect(remarks.find("call without a closed effect summary") !=
                   std::string::npos &&
               remarks.find("unknown memory/alias effects") !=
                   std::string::npos &&
               remarks.find("unsupported failure discharge family") !=
                   std::string::npos,
           "missed remarks explain unknown-call, alias and unsupported failure "
           "boundaries");
    const auto repeated = OptimizationPipeline().run(
        {.hir = frontend.hir,
         .mir = frontend.mir,
         .level = level,
         .nativeProof = frontend.nativeRegionProof()});
    expect(serializeOptimizationReportJson(optimized.report, "test") ==
               serializeOptimizationReportJson(repeated.report, "test"),
           "barrier reports remain deterministic");
  }

  MirInstruction raw;
  raw.rawMemoryAccess = true;
  raw.unsafeOperation = UnsafeOperationKind::RawDereference;
  expect(mirOptimizationBarrierReason(frontend.mir, raw)
                 .find("unsafe/raw-memory") != std::string::npos,
         "raw-memory reason derives from MIR metadata");
  MirInstruction synchronization;
  synchronization.kind = MirInstructionKind::Call;
  synchronization.synchronization.kind =
      SynchronizationOperationKind::AtomicLoad;
  expect(mirOptimizationBarrierReason(frontend.mir, synchronization)
                 .find("synchronization") != std::string::npos,
         "even an atomic load is a synchronization barrier");
  MirInstruction cleanup;
  cleanup.kind = MirInstructionKind::Drop;
  expect(mirOptimizationBarrierReason(frontend.mir, cleanup)
                 .find("cleanup/lifecycle") != std::string::npos,
         "cleanup reason derives from the authoritative effect model");
}
} // namespace

int main() {
  testCensus();
  testOwnedPassiveConstructionProfile();
  testInPlaceConstructorEffects();
  testCallableBodySignatures();
  const auto frontend =
      lang::Frontend().analyze("optimizer-conformance.gti", R"(
struct UserRecord { mut int32_t value = 1;  public: UserRecord() = default; };
extern "C" { void analysis_barrier(); }
int constant() { return (42); }
int guarded_array() {
  mut int index = 1;
  int values[2] = {3, 4};
  bool fence = true;
  return values[index];
}
int32_t opaque_boundary(mut UserRecord& record, int32_t divisor) {
  if (record.value >= 0 && record.value < 10) {
    analysis_barrier();
    return (record.value + 1) / divisor;
  }
  return 0;
}
int main() { return constant(); }
)");
  expect(frontend.canGenerateCode(),
         "conformance fixture must lower successfully");
  if (frontend.canGenerateCode()) {
    testUnknownVocabulary(frontend);
    testPreservation(frontend);
    testComputeEffects(frontend);
    testKnownBarriers(frontend);
  }
  return failures == 0 ? 0 : 1;
}
