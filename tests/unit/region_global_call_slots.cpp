// Global output records use each invocation's actual fresh signature slots,
// including two calls of the same callee in one caller.
#include "../../src/compiler/mir_invocation_queries.h"
#include "../../src/compiler/regions/globals.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/region_check.h"
#include "gti/region_global_effects.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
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
      const auto invocations = bodyGlobalInvocations(*body, hir, mir, queries);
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
  if (!gti_test::accepted(result) || !result.mirValid) {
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
    const auto rows = programGlobalEffects(hir, observed, local);
    if (const auto found = rows.find({MirBodyKind::Function, target});
        found != rows.end())
      retained = found->second.known &&
                 std::ranges::find(found->second.accesses.writes, written) !=
                     found->second.accesses.writes.end();
  };
  const auto result =
      Frontend(options).analyze("global-failure-cleanup.gti", R"(
namespace numbers { using Number = uint8_t; }
mut int state = 0;
class Cleanup { public: Cleanup() {} ~Cleanup() { state = 1; } };
int convert(int value) { Cleanup cleanup{}; return int(numbers::Number(value)); }
int main() { return convert(1); }
)");
  if (!gti_test::accepted(result) || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  return normalDrop && failureDrop && retained ? 0 : 2;
}

// Taking a reference out of a holder, or storing a finished value in one, runs
// no code of the program, so it reaches no global. This tests the invocation
// collector only; the operand-free synthetic instructions are not admitted as
// verified MIR.
GTI_UNIT_TEST(region_global_holder_operations) {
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
      const auto rows = bodyGlobalInvocations(body, hir, mir, queries);
      if (!rows.empty())
        ++failures;
    }
  };
  const auto result = Frontend(options).analyze("global-holder-barrier.gti",
                                                "int main() { return 0; }");
  return gti_test::accepted(result) && result.mirValid && failures == 0 ? 0 : 1;
}

// An operation reaches a global through the code that it runs, which MIR names:
// the constructor of a new element and every destructor of an ended one. A
// borrow runs none, and what is behind a raw pointer is for unsafe code to
// answer.
GTI_UNIT_TEST(region_global_operation_code) {
  using namespace lang;
  using namespace lang::regions;
  bool destroyed = false, plainDestroyed = false, constructed = false;
  bool borrowed = false, rawBorrowed = false;
  int failures = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    std::set<CalleeKey> own;
    for (const auto &one : hir.constructorInstances())
      if (one.source && one.source->name().lexeme == "Loud")
        own.emplace(MirBodyKind::Constructor, one.id);
    for (const auto &one : hir.destructorInstances())
      if (one.source && one.source->name().lexeme == "Loud")
        own.emplace(MirBodyKind::Destructor, one.id);
    const auto visit = [&](const MirBody &body) {
      mir_detail::MirInvocationQueries queries(mir);
      const auto rows = bodyGlobalInvocations(body, hir, mir, queries);
      for (const auto &block : body.blocks)
        for (const auto &instruction : block.instructions) {
          const auto row = std::ranges::find(rows, instruction.id,
                                             &GlobalInvocation::instruction);
          const bool none = row == rows.end();
          const bool runsOwn =
              !none && std::ranges::any_of(row->invokes, [&](const auto &key) {
                return own.contains(key);
              });
          switch (instruction.intrinsic) {
          case IntrinsicKind::ObjectBorrowOwned:
          case IntrinsicKind::ObjectBorrowOwnedMut:
            borrowed = true;
            failures += !none;
            break;
          case IntrinsicKind::RawBorrow:
          case IntrinsicKind::RawBorrowMut:
            rawBorrowed = true;
            failures += !none;
            break;
          case IntrinsicKind::ObjectDestroy:
            destroyed |= runsOwn;
            plainDestroyed |= none;
            break;
          case IntrinsicKind::ObjectConstruct:
          case IntrinsicKind::ObjectConstructOwned:
            constructed |= runsOwn;
            break;
          default:
            break;
          }
        }
    };
    for (const auto address : enumerateMirBodyAddresses(mir))
      if (const auto *body = findMirBody(mir, address))
        visit(*body);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result =
      Frontend(options).analyze("global-operation-code.gti", R"(
import std.vector;
import std.memory;
mut int state = 0;
class Loud { public: Loud(int n) { state = n; } ~Loud() { state = 2; } };
int read(std::vector<int>& values) { return values[0]; }
void write(mut std::vector<int>& values) { values[0] = 3; }
void destroy(mut std::vector<int>& values) { values.pop_back(); }
void loud(mut std::vector<Loud>& values) { values.emplace_back(1); values.pop_back(); }
int rawRead(const int* ptr, int& owner) {
  unsafe { return std::assume_ref(ptr, owner); }
}
void rawWrite(int* ptr, mut int& owner) {
  unsafe { std::assume_mut(ptr, owner) = 4; }
}
int main() {
  mut std::vector<int> values{}; mut std::vector<Loud> others{};
  values.push_back(1); write(values); int v = read(values); destroy(values); loud(others);
  return v;
}
)",
                                {root / "prelude.gti"}, {}, {root});
  if (!gti_test::accepted(result) || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  if (!destroyed || !plainDestroyed || !constructed || !borrowed ||
      !rawBorrowed || failures) {
    std::cerr << "destroyed=" << destroyed << " plain=" << plainDestroyed
              << " constructed=" << constructed << " borrowed=" << borrowed
              << " raw=" << rawBorrowed << " failures=" << failures << '\n';
    return 2;
  }
  return 0;
}

// Real native conversion formation, with identity/coverage mutations.
// Test keys deliberately stand in for independently validated driver inputs;
// production must never construct persistent keys from these ordinals.
GTI_UNIT_TEST(region_global_mir_conversion_inventory) {
  using namespace lang;
  using namespace lang::regions;
  int failures = 0;
  bool inspected = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                           const MirProgram &mir) {
    inspected = true;
    std::map<CalleeKey, std::string> owners;
    for (const auto address : enumerateMirBodyAddresses(mir)) {
      const CalleeKey key{address.kind, address.owner};
      const auto *f = address.kind == MirBodyKind::Function
                          ? mir.findFunctionInstance(address.owner)
                          : nullptr;
      const auto *c = address.kind == MirBodyKind::Constructor
                          ? mir.findConstructorInstance(address.owner)
                          : nullptr;
      const auto *d = address.kind == MirBodyKind::Destructor
                          ? mir.findDestructorInstance(address.owner)
                          : nullptr;
      if ((f && f->definitionKind != MirDefinitionKind::Source) ||
          (c && c->definitionKind != MirDefinitionKind::Source) ||
          (d && d->definitionKind != MirDefinitionKind::Source))
        continue;
      owners.emplace(key, "test-body-" + std::to_string(owners.size()));
    }
    const auto collected =
        collectMirRegionConversions(hir, mir, "unit", owners);
    if (!collected || collected->size() != 2 ||
        mir.nativeCallbackAdapters().empty()) {
      ++failures;
      return;
    }
    const auto target = mir.nativeCallbackAdapters().front().target;
    const CalleeKey targetKey{MirBodyKind::Function, target};
    for (const auto &[site, conversion] : *collected) {
      failures +=
          conversion.family != RegionGlobalObligation::Family::NativeCallbacks;
      failures += conversion.targetUnit != "unit";
      failures += conversion.targetBody != owners.at(targetKey);
      failures += site.first.empty() || site.second.empty();
    }
    auto missing = owners;
    missing.erase(targetKey);
    failures +=
        collectMirRegionConversions(hir, mir, "unit", missing).has_value();
    auto duplicate = owners;
    if (duplicate.size() < 2) {
      ++failures;
    } else {
      auto first = duplicate.begin();
      auto second = std::next(first);
      second->second = first->second;
      failures +=
          collectMirRegionConversions(hir, mir, "unit", duplicate).has_value();
    }
    auto omitted = hir;
    const_cast<HirFunctionInstance *>(omitted.findFunctionInstance(target))
        ->bodyOmitted = true;
    failures +=
        collectMirRegionConversions(omitted, mir, "unit", owners).has_value();
    const auto sameUnit =
        [&](CalleeKey) -> std::optional<RegionConversionBodyIdentity> {
      return RegionConversionBodyIdentity{"unit", "not-an-import"};
    };
    auto foreign = mir;
    const_cast<MirFunctionInstance *>(foreign.findFunctionInstance(target))
        ->linkage = LanguageLinkage::C;
    failures +=
        collectMirRegionConversions(hir, foreign, "unit", owners).has_value();
    auto unformed = mir;
    bool removed = false;
    for (const auto address : enumerateMirBodyAddresses(unformed)) {
      auto *body = const_cast<MirBody *>(findMirBody(unformed, address));
      for (auto &block : body->blocks)
        for (auto &instruction : block.instructions)
          if (instruction.operation == MirOperation::NativeCallback) {
            instruction.tombstone = true;
            removed = true;
          }
    }
    failures +=
        !removed ||
        collectMirRegionConversions(hir, unformed, "unit", owners).has_value();
    // An imported declaration is target-only. A local placeholder identity
    // cannot replace the missing foreign-unit mapping.
    auto imported = mir;
    auto *declaration = const_cast<MirFunctionInstance *>(
        imported.findFunctionInstance(target));
    declaration->definitionKind = MirDefinitionKind::Declaration;
    declaration->body = {};
    declaration->body.entry = 1;
    auto &block = declaration->body.blocks.emplace_back();
    block.id = 1;
    block.reachable = true;
    block.terminator.kind = MirTerminatorKind::Unreachable;
    failures +=
        collectMirRegionConversions(hir, imported, "unit", owners).has_value();
    failures +=
        collectMirRegionConversions(hir, imported, "unit", missing).has_value();
    failures +=
        collectMirRegionConversions(hir, imported, "unit", missing, sameUnit)
            .has_value();
    const auto lookup =
        [&](CalleeKey key) -> std::optional<RegionConversionBodyIdentity> {
      if (key == targetKey)
        return RegionConversionBodyIdentity{"dependency", "callback"};
      return std::nullopt;
    };
    // A MIR declaration alone cannot override a local HIR definition.
    failures +=
        collectMirRegionConversions(hir, imported, "unit", missing, lookup)
            .has_value();
    auto importedHir = hir;
    auto *external = const_cast<HirFunctionInstance *>(
        importedHir.findFunctionInstance(target));
    external->source = nullptr;
    external->body = {};
    failures += collectMirRegionConversions(importedHir, imported, "unit",
                                            missing, sameUnit)
                    .has_value();
    failures +=
        collectMirRegionConversions(importedHir, imported, "unit", missing)
            .has_value();
    const auto mapped = collectMirRegionConversions(importedHir, imported,
                                                    "unit", missing, lookup);
    declaration->definitionKind = MirDefinitionKind::RuntimeBinding;
    failures += collectMirRegionConversions(importedHir, imported, "unit",
                                            missing, lookup)
                    .has_value();
    failures += !mapped || mapped->size() != collected->size();
    if (mapped)
      for (const auto &[site, conversion] : *mapped)
        failures += conversion.targetUnit != "dependency" ||
                    conversion.targetBody != "callback";
  };
  const auto result = Frontend(options).analyze("conversion-inventory.gti", R"(
using Hook = (int32_t) -> int32_t;
int32_t callback(int32_t n) { return n; }
Hook make() { return callback; }
int main() { Hook first = make(); Hook second = callback;
  unsafe { return first(second(0)); } }
)");
  return failures + !inspected + !gti_test::accepted(result) + !result.mirValid;
}

GTI_UNIT_TEST(region_global_mir_conversion_inventory_empty) {
  using namespace lang;
  using namespace lang::regions;
  bool inspected = false, empty = false, refusesMissing = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                           const MirProgram &mir) {
    inspected = true;
    std::map<CalleeKey, std::string> owners;
    for (const auto address : enumerateMirBodyAddresses(mir))
      owners.emplace(CalleeKey{address.kind, address.owner},
                     "test-body-" + std::to_string(owners.size()));
    const auto result = collectMirRegionConversions(hir, mir, "unit", owners);
    empty = result && result->empty();
    owners.erase(owners.begin());
    refusesMissing = !collectMirRegionConversions(hir, mir, "unit", owners);
  };
  const auto result = Frontend(options).analyze("empty-inventory.gti",
                                                "int main() { return 0; }");
  return !inspected || !empty || !refusesMissing || !gti_test::accepted(result);
}

namespace {
using ConversionFixtureCheck =
    std::function<int(const lang::HirProgram &, const lang::MirProgram &,
                      const std::map<lang::regions::CalleeKey, std::string> &,
                      const lang::regions::MirRegionConversions &)>;
int checkConversionFixture(const std::string &source, bool concurrent,
                           const ConversionFixtureCheck &check) {
  using namespace lang;
  using namespace lang::regions;
  int failures = 0;
  bool inspected = false;
  FrontendOptions options;
  if (concurrent) {
    options.target = TargetInfo::host();
    options.target.executionProfile = ExecutionProfile::Concurrent;
    options.target.runtimeCapabilities.threads = true;
  }
  options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                           const MirProgram &mir) {
    inspected = true;
    std::map<CalleeKey, std::string> owners;
    for (const auto address : enumerateMirBodyAddresses(mir)) {
      const auto *f = address.kind == MirBodyKind::Function
                          ? mir.findFunctionInstance(address.owner)
                          : nullptr;
      const auto *c = address.kind == MirBodyKind::Constructor
                          ? mir.findConstructorInstance(address.owner)
                          : nullptr;
      const auto *d = address.kind == MirBodyKind::Destructor
                          ? mir.findDestructorInstance(address.owner)
                          : nullptr;
      if ((f && f->definitionKind != MirDefinitionKind::Source) ||
          (c && c->definitionKind != MirDefinitionKind::Source) ||
          (d && d->definitionKind != MirDefinitionKind::Source))
        continue;
      // Test identities only: production supplies authenticated persistent
      // keys.
      owners.emplace(CalleeKey{address.kind, address.owner},
                     "fixture-body-" + std::to_string(owners.size()));
    }
    const auto found = collectMirRegionConversions(hir, mir, "fixture", owners);
    if (!found) {
      ++failures;
      return;
    }
    failures += check(hir, mir, owners, *found);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "conversion-fixture.gti", source,
      {root / "prelude.gti"}, {}, {root});
  if (!gti_test::accepted(result) || !result.mirValid)
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
  return failures + !inspected + !gti_test::accepted(result) + !result.mirValid;
}
} // namespace

GTI_UNIT_TEST(region_global_real_pointer_conversion_inventory) {
  return checkConversionFixture(
      R"(
import std.functional;
int increment(int value) { return value + 1; }
int main() {
  std::function_ptr<int(int)> first{increment};
  std::function_ptr<int(int)> second{[](int value) -> int { return value + 2; }};
  return first(1) + second(1);
}
)",
      false,
      [](const auto &hir, const auto &mir, const auto &owners,
         const auto &inventory) {
        using namespace lang;
        using namespace lang::regions;
        int failures = 0;
        bool function = false, lambda = false, mutated = false;
        auto missing = mir;
        for (const auto address : enumerateMirBodyAddresses(mir)) {
          const auto *body = findMirBody(mir, address);
          for (const auto &block : body->blocks)
            for (const auto &instruction : block.instructions) {
              if (instruction.tombstone ||
                  (!instruction.functionPointerFunctionTarget &&
                   !instruction.functionPointerLambdaTarget))
                continue;
              function |= instruction.functionPointerFunctionTarget.has_value();
              lambda |= instruction.functionPointerLambdaTarget.has_value();
              const CalleeKey target =
                  instruction.functionPointerFunctionTarget
                      ? CalleeKey{MirBodyKind::Function,
                                  *instruction.functionPointerFunctionTarget}
                      : CalleeKey{MirBodyKind::Lambda,
                                  *instruction.functionPointerLambdaTarget};
              const auto site = std::pair{
                  owners.at({address.kind, address.owner}),
                  "mir:" + std::to_string(instruction.id) + ":pointer"};
              const auto found = inventory.find(site);
              failures +=
                  found == inventory.end() ||
                  found->second !=
                      RegionConversion{
                          RegionGlobalObligation::Family::FunctionPointers,
                          "fixture", owners.at(target)};
              if (!mutated && instruction.intrinsic ==
                                  IntrinsicKind::FunctionPointerFromItem) {
                auto *changed =
                    const_cast<MirBody *>(findMirBody(missing, address));
                for (auto &b : changed->blocks)
                  for (auto &i : b.instructions)
                    if (i.id == instruction.id) {
                      i.functionPointerFunctionTarget.reset();
                      i.functionPointerLambdaTarget.reset();
                      mutated = true;
                    }
              }
            }
        }
        failures += !function || !lambda || !mutated;
        failures += collectMirRegionConversions(hir, missing, "fixture", owners)
                        .has_value();
        return failures;
      });
}

GTI_UNIT_TEST(region_global_real_thread_conversion_inventory) {
  return checkConversionFixture(
      R"(
import std.thread;
import std.utility;
void worker() {}
int main() {
  auto started = std::thread::start(worker);
  if (!started) return 1;
  mut auto first = std::move(started).value();
  auto other = std::thread::start([]() -> void {});
  if (!other) { [[discard]] first.join(); return 2; }
  mut auto second = std::move(other).value();
  if (!first.join() || !second.join()) return 3;
  return 0;
}
)",
      true,
      [](const auto &hir, const auto &mir, const auto &owners,
         const auto &inventory) {
        using namespace lang;
        using namespace lang::regions;
        bool function = false, lambda = false;
        int failures = 0;
        std::optional<MirThreadTaskAdapterId> selected;
        for (const auto &adapter : mir.threadTaskAdapters()) {
          if (adapter.scoped)
            continue;
          selected = adapter.id;
          function |= adapter.functionTarget.has_value();
          lambda |= adapter.lambdaTarget.has_value();
          const CalleeKey target =
              adapter.functionTarget
                  ? CalleeKey{MirBodyKind::Function, *adapter.functionTarget}
                  : CalleeKey{MirBodyKind::Lambda, *adapter.lambdaTarget};
          const auto site = std::pair{
              owners.at({adapter.sourceBody.kind, adapter.sourceBody.owner}),
              "mir:" + std::to_string(adapter.spawnInstruction) + ":thread"};
          const auto found = inventory.find(site);
          failures += found == inventory.end() ||
                      found->second !=
                          RegionConversion{
                              RegionGlobalObligation::Family::NativeCallbacks,
                              "fixture", owners.at(target)};
        }
        if (!selected)
          return failures + 1;
        auto wrongSite = mir;
        ++const_cast<MirThreadTaskAdapter *>(
              wrongSite.findThreadTaskAdapter(*selected))
              ->spawnInstruction;
        failures +=
            collectMirRegionConversions(hir, wrongSite, "fixture", owners)
                .has_value();
        auto wrongId = mir;
        const_cast<MirThreadTaskAdapter *>(
            wrongId.findThreadTaskAdapter(*selected))
            ->id = 0;
        failures += collectMirRegionConversions(hir, wrongId, "fixture", owners)
                        .has_value();
        return failures + !function + !lambda;
      });
}

GTI_UNIT_TEST(region_global_real_scoped_conversion_inventory) {
  return checkConversionFixture(
      R"(
import std.thread;
void worker() {}
int main() { if (!std::parallel_invoke(worker, worker)) return 1; return 0; }
)",
      true,
      [](const auto &hir, const auto &mir, const auto &owners,
         const auto &inventory) {
        using namespace lang;
        using namespace lang::regions;
        int failures = 0;
        bool inspected = false;
        for (const auto address : enumerateMirBodyAddresses(mir)) {
          const auto *body = findMirBody(mir, address);
          for (const auto &block : body->blocks)
            for (const auto &instruction : block.instructions) {
              if (instruction.tombstone ||
                  instruction.scopedThreadTasks.size() != 2)
                continue;
              inspected = true;
              failures += instruction.operands.size() != 2 ||
                          instruction.intrinsic != IntrinsicKind::ThreadScope;
              std::set<std::string> sites;
              for (std::size_t i = 0; i < 2; ++i) {
                const auto *adapter = mir.findThreadTaskAdapter(
                    instruction.scopedThreadTasks[i].adapter);
                if (!adapter || !adapter->functionTarget) {
                  ++failures;
                  continue;
                }
                failures += !adapter->scoped || adapter->scopeArgument != i;
                const auto spelling = "mir:" + std::to_string(instruction.id) +
                                      ":thread-scope:" + std::to_string(i);
                sites.insert(spelling);
                const auto found = inventory.find(
                    {owners.at({address.kind, address.owner}), spelling});
                failures +=
                    found == inventory.end() ||
                    found->second !=
                        RegionConversion{
                            RegionGlobalObligation::Family::NativeCallbacks,
                            "fixture",
                            owners.at({MirBodyKind::Function,
                                       *adapter->functionTarget})};
              }
              failures += sites.size() != 2;
              // Swapping two adapters of the SAME target still changes which
              // operand/lane the adapter proves. It must not pass by target
              // alone.
              auto swapped = mir;
              auto missing = mir;
              for (auto *program : {&swapped, &missing}) {
                auto *changed =
                    const_cast<MirBody *>(findMirBody(*program, address));
                for (auto &b : changed->blocks)
                  for (auto &i : b.instructions)
                    if (i.id == instruction.id) {
                      if (program == &swapped)
                        std::swap(i.scopedThreadTasks[0],
                                  i.scopedThreadTasks[1]);
                      else
                        i.scopedThreadTasks.pop_back();
                    }
              }
              failures +=
                  collectMirRegionConversions(hir, swapped, "fixture", owners)
                      .has_value();
              failures +=
                  collectMirRegionConversions(hir, missing, "fixture", owners)
                      .has_value();
            }
        }
        return failures + !inspected;
      });
}

// Proves that an ambient read is checked after the same call's activation,
// and that parking keeps the new exclusive loan live through the read.
GTI_UNIT_TEST(region_global_activation_invocation_point) {
  using namespace lang;
  using namespace lang::regions;
  bool inspected = false, earlier = false, conflict = false, verified = false;
  FrontendOptions options;
  options.overlook = [](const Diagnostic &error) {
    return error.code == "GTI-S2127" || error.code == "GTI-S2017" ||
           error.code == "GTI-S2045";
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    for (const auto &function : hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != "badReceiver")
        continue;
      inspected = true;
      auto generated =
          generateBody(hir, mir, types, {MirBodyKind::Function, function.id},
                       {}, {}, &function.body, {});
      const auto solved = solve(generated.problem);
      if (verifySolution(generated.problem, solved))
        return;
      const auto origins = bodyGlobalLoanOrigins(generated, solved, types, hir);
      if (!origins.known)
        return;
      const auto *body = findMirBody(mir, {MirBodyKind::Function, function.id});
      for (const auto &block : body->blocks)
        for (const auto &instruction : block.instructions) {
          if (instruction.kind != MirInstructionKind::Call ||
              !instruction.functionTarget)
            continue;
          const auto *callee =
              hir.findFunctionInstance(*instruction.functionTarget);
          if (!callee || !callee->source ||
              callee->source->name().lexeme != "during")
            continue;
          const auto preparation =
              generated.invocationPreparationPoints.find(instruction.id);
          const auto invocation =
              generated.instructionPoints.find(instruction.id);
          if (preparation == generated.invocationPreparationPoints.end() ||
              invocation == generated.instructionPoints.end() ||
              preparation->second >= invocation->second)
            return;
          RegionGlobalEffects reads{.known = true};
          for (LoanIndex i = 0; i < generated.problem.loans.size(); ++i) {
            const auto &loan = generated.problem.loans[i];
            if (!loan.exclusive || loan.issued != preparation->second ||
                generated.loans[i] != instruction.id)
              continue;
            earlier = true;
            for (const auto &origin : origins.loans[i])
              reads.accesses.reads.push_back(origin.place);
          }
          if (reads.accesses.reads.empty())
            return;
          const Point at = invocation->second;
          if (!constrainGlobalBody(generated, solved, {{instruction.id, reads}},
                                   types, hir))
            return;
          const auto augmented = solve(generated.problem);
          verified = !verifySolution(generated.problem, augmented);
          for (const auto &found : augmented.conflicts) {
            const auto &access = generated.problem.accesses[found.access];
            const auto &loan = generated.problem.loans[found.loan];
            conflict |= access.at == at && access.kind == AccessKind::Read &&
                        loan.exclusive && loan.issued == preparation->second;
          }
          return;
        }
    }
  };
  (void)Frontend(options).analyze("activation-invocation.gti", R"(
struct State {
  mut int n = 1;
  State() = default;
  int read() { return this.n; }
  int during() mut { return readGlobal(); }
  void set(int value) mut { this.n = value; }
};
mut State state{};
int readGlobal() { return state.n; }
int badReceiver() { return state.during(); }
int goodLocalReceiver() { mut State local{}; return local.during(); }
int goodNestedRead() { state.set(readGlobal()); return state.n; }
int goodSharedReceiver() { return state.read(); }
int badAlias() { mut State& alias = state; return alias.during(); }
int main() { return goodLocalReceiver() + goodNestedRead() + goodSharedReceiver(); }
)");
  return !inspected || !earlier || !conflict || !verified;
}

// The helper derives caller conditions from real MIR but cannot discharge a
// linked family, even when no caller loan is live.
GTI_UNIT_TEST(region_global_symbolic_caller_obligations) {
  using namespace lang;
  using namespace lang::regions;
  int failures = 0;
  std::set<std::string> seen;
  FrontendOptions options;
  options.overlook = [](const Diagnostic &error) {
    return error.code == "GTI-S2127" || error.code == "GTI-S2017" ||
           error.code == "GTI-S2045";
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    GlobalEffectsTable transitive;
    // Derive the test method's symbolic row from its actual native call.
    for (const auto &function : hir.functionInstances()) {
      if (!function.source || (function.source->name().lexeme != "during" &&
                               function.source->name().lexeme != "set"))
        continue;
      const CalleeKey key{MirBodyKind::Function, function.id};
      const auto *body = findMirBody(mir, {key.first, key.second});
      if (!body) {
        ++failures;
        continue;
      }
      if (function.source->name().lexeme == "set") {
        const auto generated =
            generateBody(hir, mir, types, {MirBodyKind::Function, function.id},
                         {}, {}, &function.body, {});
        const auto solution = solve(generated.problem);
        if (verifySolution(generated.problem, solution)) {
          ++failures;
          continue;
        }
        transitive.emplace(key,
                           bodyGlobalEffects(generated, solution, types, hir));
        continue;
      }
      const auto direct = bodyGlobalCallEffects(*body, hir, mir, {});
      if (direct.size() != 1) {
        ++failures;
        continue;
      }
      transitive.emplace(key, direct.begin()->second);
    }
    for (const auto &function : hir.functionInstances()) {
      if (!function.source)
        continue;
      const std::string name = function.source->name().lexeme;
      if (name != "sharedLive" && name != "sharedDead" &&
          name != "exclusiveLive" && name != "resultAfter" &&
          name != "activation" && name != "dormant" && name != "reborrow" &&
          name != "branchLive" && name != "branchDead")
        continue;
      seen.insert(name);
      auto generated =
          generateBody(hir, mir, types, {MirBodyKind::Function, function.id},
                       {}, {}, &function.body, {});
      const auto solved = solve(generated.problem);
      const auto *body = findMirBody(mir, {MirBodyKind::Function, function.id});
      if (!body) {
        ++failures;
        continue;
      }
      const auto calls = bodyGlobalCallEffects(*body, hir, mir, transitive);
      // These strings are fixture-only identity evidence, never a production
      // stable-site construction algorithm.
      std::map<MirInstructionId, std::string> sites;
      for (const auto &[id, point] : generated.instructionPoints)
        sites.emplace(id, name + ":fixture:" + std::to_string(id));
      for (const auto id : generated.loans)
        sites.emplace(id, name + ":fixture:" + std::to_string(id));
      const auto row = bodyGlobalCallbackObligations(
          generated, solved, calls, types, hir, *body, mir, transitive, sites);
      // This lends for good what can change, whatever its caller provides.
      if (name == "resultAfter") {
        failures += row.has_value();
        continue;
      }
      if (!row) {
        ++failures;
        continue;
      }
      if (name == "reborrow") {
        // The outer loan alone would also conflict. Require both witnesses.
        if (generated.loans.size() != 2 || calls.size() != 1 ||
            row->obligations.size() != 2 ||
            generated.loans.front() == generated.loans.back()) {
          ++failures;
          continue;
        }
        for (const auto id : generated.loans)
          failures += std::ranges::none_of(
              row->obligations, [&](const auto &condition) {
                return condition.exclusive &&
                       condition.borrowSite == sites.at(id) &&
                       condition.callSite == sites.at(calls.begin()->first);
              });
      }
      failures += !row->known || !row->invokesNativeCallbacks;
      const bool live = name == "sharedLive" || name == "exclusiveLive" ||
                        name == "activation" || name == "reborrow" ||
                        name == "branchLive";
      // Before activation the receiver reservation still excludes writes.
      if (row->obligations.empty() == (live || name == "dormant")) {
        std::cerr << name << ": unexpected live loan count "
                  << row->obligations.size() << "\n";
        ++failures;
      }
      if (name == "sharedLive" || name == "dormant")
        for (const auto &condition : row->obligations)
          failures += condition.exclusive;
      if (name == "exclusiveLive" || name == "activation" || name == "reborrow")
        failures +=
            std::ranges::none_of(row->obligations, [](const auto &condition) {
              return condition.exclusive;
            });
      failures += regionGlobalObligationsSatisfied(*row, nullptr, nullptr);
      auto ordinary = generated;
      // C can run whatever another part of the program gave it. That is a
      // conflict for what is lent then, and nothing to anything else.
      const bool constrained =
          constrainGlobalBody(ordinary, solved, calls, types, hir);
      const auto judged = solve(ordinary.problem);
      if (!constrained || verifySolution(ordinary.problem, judged) ||
          judged.conflicts.empty() == (live || name == "dormant")) {
        std::cerr << name << ": " << judged.conflicts.size()
                  << " conflicts with what C can run\n";
        ++failures;
      }
      failures += bodyGlobalCallbackObligations(generated, solved, calls, types,
                                                hir, *body, mir, transitive, {})
                      .has_value();
      auto noBoundary = generated;
      noBoundary.invocationPreparationPoints.clear();
      failures +=
          bodyGlobalCallbackObligations(noBoundary, solved, calls, types, hir,
                                        *body, mir, transitive, sites)
              .has_value();
      if (calls.empty()) {
        ++failures;
        continue;
      }
      auto missing = calls;
      missing.erase(missing.begin());
      failures +=
          bodyGlobalCallbackObligations(generated, solved, missing, types, hir,
                                        *body, mir, transitive, sites)
              .has_value();
      // Synthetic retirement control on real generated facts: distinguish
      // propagation of retirement from source-level retirement generation.
      if (name == "sharedLive") {
        auto late = generated;
        auto &point = late.instructionPoints.at(calls.begin()->first);
        ++point;
        if (point >= generated.problem.pointCount ||
            bodyGlobalCallbackObligations(late, solved, calls, types, hir,
                                          *body, mir, transitive, sites)) {
          std::cerr << "late boundary at " << point << "/"
                    << generated.problem.pointCount << "\n";
          ++failures;
        }
        auto damaged = solved;
        damaged.batches.clear();
        failures +=
            bodyGlobalCallbackObligations(generated, damaged, calls, types, hir,
                                          *body, mir, transitive, sites)
                .has_value();
        auto retired = generated;
        const auto at =
            retired.invocationPreparationPoints.at(calls.begin()->first);
        for (LoanIndex loan = 0; loan < retired.problem.loans.size(); ++loan)
          retired.problem.retired.emplace_back(loan, at);
        const auto retiredSolution = solve(retired.problem);
        const auto afterRetirement = bodyGlobalCallbackObligations(
            retired, retiredSolution, calls, types, hir, *body, mir, transitive,
            sites);
        failures += !afterRetirement || !afterRetirement->obligations.empty();
      }
      auto unknown = calls;
      for (auto &[id, effect] : unknown)
        effect = {};
      failures +=
          bodyGlobalCallbackObligations(generated, solved, unknown, types, hir,
                                        *body, mir, transitive, sites)
              .has_value();
    }
  };
  (void)Frontend(options).analyze("symbolic-caller-obligations.gti", R"(
mut int number = 1;
extern "C" { void boundary(); int tick(); }
int sharedLive() { int& kept = number; boundary(); return kept; }
int sharedDead() { int& kept = number; int copy = kept; boundary(); return copy; }
int exclusiveLive() { mut int& kept = number; kept = 2; boundary(); kept = 3; return kept; }
mut int& resultAfter() { boundary(); return number; }
struct State {
  mut int n = 1;
  State() = default;
  int during() mut { boundary(); return 0; }
  void set(int value) mut { this.n = value; }
};
mut State state{};
int activation() { return state.during(); }
int dormant() { state.set(tick()); return state.n; }
int reborrow() { mut int& outer = number; mut int& inner = outer;
  boundary(); inner = 3; return inner; }
int branchLive(bool choose) { int& kept = number;
  if (choose) { boundary(); return kept; } return 0; }
int branchDead(bool choose) { int& kept = number;
  if (choose) { return kept; } boundary(); return 0; }
int main() { return 0; }
)");
  return failures + (seen.size() != 9);
}

// An ambient borrower imposes a condition on all its callers, including
// callers without loans and mutually recursive call paths.
GTI_UNIT_TEST(region_global_callback_comparison) {
  using namespace lang;
  using namespace lang::regions;
  int failures = 0;
  bool inspected = false;
  FrontendOptions options;
  options.overlook = [](const Diagnostic &error) {
    return error.code == "GTI-S2127" || error.code == "GTI-S2017" ||
           error.code == "GTI-S2045";
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    inspected = true;
    const auto ordinary = checkRegions(hir, mir, schemes, true);
    GlobalEffectsTable effects, repeat, other, invalid;
    auto report =
        checkWithCallbackEffects(hir, mir, schemes, true, "one", effects);
    (void)checkWithCallbackEffects(hir, mir, schemes, true, "one", repeat);
    (void)checkWithCallbackEffects(hir, mir, schemes, true, "two", other);
    (void)checkWithCallbackEffects(hir, mir, schemes, true, "", invalid);
    if (effects != repeat || ordinary.bodies.size() != report.bodies.size()) {
      ++failures;
      return;
    }
    for (std::size_t i = 0; i < ordinary.bodies.size(); ++i) {
      const auto &a = ordinary.bodies[i];
      const auto &b = report.bodies[i];
      if (a.verdict != b.verdict || a.constraints != b.constraints ||
          a.row != b.row || a.inferred != b.inferred ||
          a.unsupported != b.unsupported || a.errors.size() != b.errors.size())
        ++failures;
    }
    std::map<std::string, RegionGlobalEffects> rows;
    for (const auto &f : hir.functionInstances()) {
      if (!f.source)
        continue;
      const auto name = std::string(f.source->name().lexeme);
      const CalleeKey key{MirBodyKind::Function, f.id};
      if (!effects.contains(key))
        continue;
      const auto &row = effects.at(key);
      rows.emplace(name, row);
      if (!row.obligations.empty() &&
          (invalid.at(key).known || !other.at(key).known ||
           other.at(key).obligations == row.obligations))
        ++failures;
    }
    for (const auto name : {"live", "same", "left", "right", "outer", "dead"}) {
      const auto &row = rows[name];
      const auto count = std::string_view(name) == "dead"    ? 0u
                         : std::string_view(name) == "outer" ? 2u
                                                             : 1u;
      if (!row.known || !row.invokesNativeCallbacks ||
          row.obligations.size() != count) {
        std::cerr << name << " known=" << row.known
                  << " conditions=" << row.obligations.size() << '\n';
        ++failures;
      }
    }
    failures += rows["live"].obligations == rows["same"].obligations;
    failures += rows["live"].obligations != rows["left"].obligations;
    failures += rows["live"].obligations != rows["right"].obligations;
  };
  // Without an entry the program is not complete: another package can hand
  // C a callback that writes the global.
  (void)Frontend(options).analyze("callback-comparison.gti", R"(
mut int number = 1;
extern "C" { void boundary(); }
int live() { int& kept = number; boundary(); return kept; }
int same() { int& kept = number; boundary(); return kept; }
int dead() { int& kept = number; int copy = kept; boundary(); return copy; }
int left(bool stop) { if (stop) { return live(); } return right(true); }
int right(bool stop) { return left(stop); }
int outer() { int& kept = number; int value = right(true); return kept + value; }
)");
  return failures + !inspected;
}
