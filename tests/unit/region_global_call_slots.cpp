// Global output records use each invocation's actual fresh signature slots,
// including two calls of the same callee in one caller.
#include "../../src/compiler/mir_invocation_queries.h"
#include "../../src/compiler/regions/globals.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/region_global_effects.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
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
          bodyGlobalInvocations(*body, hir, mir, types, queries);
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

// Failure-side cleanup remains in the invocation graph when a scalar detector
// itself has no ambient memory effect.
GTI_UNIT_TEST(region_global_failure_cleanup_invocation) {
  using namespace lang;
  using namespace lang::regions;
  bool normalDrop = false;
  bool failureDrop = false;
  bool retained = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    MirProgram observed = mir;
    HirFunctionInstanceId target = 0;
    for (const auto &function : hir.functionInstances())
      if (function.source && function.source->name().lexeme == "convert")
        target = function.id;
    if (!target)
      return;
    auto *body = const_cast<MirBody *>(
        findMirBody(observed, {MirBodyKind::Function, target}));
    if (!body)
      return;
    // Isolate the collector's failure edges by hiding normal drops. This
    // altered observation is not admitted as a verified source program.
    for (auto &block : body->blocks)
      for (auto &instruction : block.instructions)
        if (instruction.kind == MirInstructionKind::Drop &&
            !instruction.tombstone) {
          if (block.activeFailure)
            failureDrop = true;
          else {
            normalDrop = true;
            instruction.tombstone = true;
          }
        }
    GlobalEffectsTable local;
    const RegionGlobalPlace written{"cleanup-observation", {}};
    for (const auto address : enumerateMirBodyAddresses(observed)) {
      auto &row = local[{address.kind, address.owner}];
      row.known = true;
      if (address.kind == MirBodyKind::Destructor)
        row.accesses.writes.push_back(written);
    }
    TypeTable types(observed, schemes);
    const auto rows = programGlobalEffects(hir, observed, types, local);
    if (const auto found = rows.find({MirBodyKind::Function, target});
        found != rows.end())
      retained = found->second.known &&
                 std::ranges::find(found->second.accesses.writes, written) !=
                     found->second.accesses.writes.end();
  };
  const auto result = Frontend(options).analyze("global-failure-cleanup.gti", R"(
namespace numbers { using Number = uint8_t; }
mut int state = 0;
class Cleanup { public: Cleanup() {} ~Cleanup() { state = 1; } };
int convert(int value) { Cleanup cleanup{}; return int(numbers::Number(value)); }
int main() { return convert(1); }
)");
  if (!result.canGenerateCode() || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  return normalDrop && failureDrop && retained ? 0 : 2;
}

// Incomplete intrinsic scheme facts cannot turn a trapping holder operation
// into a checked-empty ambient row. This tests the invocation collector only;
// the operand-free synthetic instructions are not admitted as verified MIR.
GTI_UNIT_TEST(region_global_trapping_holder_barrier) {
  using namespace lang;
  using namespace lang::regions;
  int failures = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    const IntrinsicKind holders[] = {
        IntrinsicKind::UniqueOwnerBorrow,
        IntrinsicKind::UniqueOwnerBorrowMut,
        IntrinsicKind::OptionalStorageRead,
        IntrinsicKind::OptionalStorageReadMut,
        IntrinsicKind::PolymorphicStorageRead,
        IntrinsicKind::PolymorphicStorageReadMut,
        IntrinsicKind::PolymorphicStorageConstruct};
    for (const auto kind : holders) {
      MirBody body;
      body.entry = 1;
      MirBlock block;
      block.id = 1;
      block.reachable = true;
      MirInstruction call;
      call.id = 1;
      call.kind = MirInstructionKind::Call;
      call.intrinsic = kind;
      block.instructions.push_back(std::move(call));
      body.blocks.push_back(std::move(block));
      mir_detail::MirInvocationQueries queries(mir);
      const auto rows = bodyGlobalInvocations(body, hir, mir, types, queries);
      if (rows.size() != 1 || !rows.front().direct.known ||
          !rows.front().direct.accesses.readsAll ||
          !rows.front().direct.accesses.writesAll)
        ++failures;
    }
  };
  const auto result = Frontend(options).analyze(
      "global-holder-barrier.gti", "int main() { return 0; }");
  return result.canGenerateCode() && result.mirValid && failures == 0 ? 0 : 1;
}

// Access modes come from sealed effects, while a loan-starting operation also
// needs its exact readonly owner witness. Missing or exclusive loans and opaque
// destruction retain the conservative barrier.
GTI_UNIT_TEST(region_global_unknown_read_modes) {
  using namespace lang;
  using namespace lang::regions;
  bool observedRead = false, missingLoan = false, exclusiveLoan = false;
  bool observedMutable = false, observedDestroy = false;
  bool rawRead = false, rawWrite = false, wrongArgument = false;
  bool nonLoanRead = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    const auto mode = [&](const MirBody &body, MirInstructionId instruction,
                          bool read, bool write) {
      mir_detail::MirInvocationQueries queries(mir);
      const auto rows = bodyGlobalInvocations(body, hir, mir, types, queries);
      const auto found =
          std::ranges::find(rows, instruction, &GlobalInvocation::instruction);
      return found != rows.end() && found->direct.known &&
             found->direct.accesses.readsAll == read &&
             found->direct.accesses.writesAll == write;
    };
    for (const auto &function : hir.functionInstances()) {
      const auto *body = findMirBody(mir, {MirBodyKind::Function, function.id});
      if (!body)
        continue;
      for (const auto &block : body->blocks)
        for (const auto &instruction : block.instructions) {
          if (instruction.intrinsic == IntrinsicKind::ObjectBorrowOwned) {
            observedRead |= mode(*body, instruction.id, true, false);
            MirBody damaged = *body;
            for (auto &b : damaged.blocks)
              for (auto &i : b.instructions)
                if (i.id == instruction.id)
                  i.loan.reset();
            missingLoan |= mode(damaged, instruction.id, true, true);
            damaged = *body;
            for (auto &b : damaged.blocks)
              for (auto &i : b.instructions)
                if (i.id == instruction.id)
                  i.borrowArgument = 0;
            wrongArgument |= mode(damaged, instruction.id, true, true);
            damaged = *body;
            if (instruction.loan)
              for (auto &loan : damaged.loans)
                if (loan.id == *instruction.loan)
                  loan.access = AccessMode::Mutable;
            exclusiveLoan |= mode(damaged, instruction.id, true, true);
          } else if (instruction.intrinsic ==
                     IntrinsicKind::ObjectBorrowOwnedMut)
            observedMutable |= mode(*body, instruction.id, true, true);
          else if (instruction.intrinsic == IntrinsicKind::ObjectDestroy)
            observedDestroy |= mode(*body, instruction.id, true, true);
          else if (instruction.intrinsic == IntrinsicKind::RawBorrow)
            rawRead |= mode(*body, instruction.id, true, false);
          else if (instruction.intrinsic == IntrinsicKind::RawBorrowMut)
            rawWrite |= mode(*body, instruction.id, true, true);
        }
    }
    // Collector-only sealed non-loan read, independent of the owner witness.
    MirBody synthetic;
    synthetic.entry = 1;
    MirBlock block;
    block.id = 1;
    block.reachable = true;
    MirInstruction read;
    read.id = 1;
    read.kind = MirInstructionKind::Call;
    read.intrinsic = IntrinsicKind::ThreadJoinable;
    block.instructions.push_back(std::move(read));
    synthetic.blocks.push_back(std::move(block));
    nonLoanRead = mode(synthetic, 1, true, false);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result =
      Frontend(options).analyze("global-read-modes.gti", R"(
import std.vector;
import std.memory;
int read(std::vector<int>& values) { return values[0]; }
void write(mut std::vector<int>& values) { values[0] = 3; }
void destroy(mut std::vector<int>& values) { values.pop_back(); }
int rawRead(const int* ptr, int& owner) {
  unsafe { return std::assume_ref(ptr, owner); }
}
void rawWrite(int* ptr, mut int& owner) {
  unsafe { std::assume_mut(ptr, owner) = 4; }
}
int main() { std::vector<int> values{}; return read(values); }
)",
                                {root / "prelude.gti"}, {}, {root});
  if (!result.canGenerateCode() || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  return observedRead && missingLoan && exclusiveLoan && observedMutable &&
                 observedDestroy && rawRead && rawWrite && wrongArgument &&
                 nonLoanRead
             ? 0
             : 2;
}
