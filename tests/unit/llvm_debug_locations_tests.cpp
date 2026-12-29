// Unoptimized debug locations expose initialized storage and source frame
// names.
#include "../../src/compiler/llvm/body.h"
#include "../../src/compiler/llvm/debug_info.h"
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/optimizer.h"
#include "unit_test.h"

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/DebugProgramInstruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>

#include <filesystem>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}

} // namespace

GTI_UNIT_TEST(llvm_debug_locations_and_native_return_types) {
  using namespace lang;
  using namespace lang::native_llvm;
  LoweredProgramBuild lowered;
  {
    auto frontend =
        Frontend({.sourceDebugProfile = SourceDebugProfile::LexicalV1})
            .analyze("debug-locations.gti", R"(
namespace example {
  int doubled(int input) {
    int local = input * 2;
    return local;
  }
  int identity(int input) { return input; }
}
int main() {
  int answer = example::doubled(21);
  return example::identity(answer) - 42;
}
)");
    require(frontend.canGenerateCode(), "invalid debug locations fixture");
    const auto *originalFunctions = frontend.mir.functionInstances().data();
    lowered = LoweredProgramBuilder().build(
        frontend.program, frontend.semantics, frontend.hir, frontend.mir,
        std::move(frontend.mir), {}, TargetInfo::host(), {},
        frontend.nativeRegionProof());
    require(lowered.valid(), "invalid debug locations lowered program");
    require(lowered.program->mir().functionInstances().data() ==
                originalFunctions,
            "sealing copied the optimized function inventory");
  }
  std::vector<LoweredProgramIssue> issues;
  auto input = verifiedLoweredProgram(std::move(*lowered.program), issues);
  require(input.has_value(), "unverified debug locations program");
  Session session(*input, {.debugInfo = true});
  lowerScalarProgram(session, planLlvmAdmission(*input, session.options()));

  const llvm::Function *doubled = nullptr;
  const llvm::Function *identity = nullptr;
  for (const auto &function : session.module()) {
    const auto *scope = function.getSubprogram();
    if (!scope)
      continue;
    if (scope->getName() == "example::doubled")
      doubled = &function;
    if (scope->getName() == "example::identity")
      identity = &function;
  }
  require(doubled && identity,
          "debug frames lost their qualified source names");
  require(doubled->getSubprogram()->getLinkageName().empty(),
          "a private execution symbol acquired a debug linkage name");
  require(
      doubled->getReturnType()->isIntegerTy(1) &&
          !doubled->getSubprogram()->getType()->getTypeArray()[0],
      "the private success register was described as a source return value");
  require(identity->getReturnType()->isIntegerTy(32) &&
              identity->getSubprogram()->getType()->getTypeArray()[0],
          "the directly returned source value lost its debug type");

  const auto *startup = session.module().getFunction("main")->getSubprogram();
  require(startup && startup->getName() == "<GTI program startup>" &&
              (startup->getFlags() & llvm::DINode::FlagArtificial),
          "the hosted entry frame masquerades as the source main");

  bool parameterAvailable = false;
  bool localAvailable = false;
  for (const auto &block : *doubled)
    for (const auto &instruction : block)
      for (const auto &record : instruction.getDbgRecordRange()) {
        const auto *variable = llvm::dyn_cast<llvm::DbgVariableRecord>(&record);
        if (!variable || variable->isKillLocation())
          continue;
        const auto name = variable->getVariable()->getName();
        if (name != "input" && name != "local")
          continue;
        const auto *expression = variable->getExpression();
        require(variable->isDbgValue() && expression->getNumElements() == 1 &&
                    expression->getElement(0) == llvm::dwarf::DW_OP_deref,
                "readability was emitted as an unbounded storage declaration");
        parameterAvailable |= name == "input";
        localAvailable |= name == "local";
      }
  require(parameterAvailable && localAvailable,
          "verified readable storage lost its debug location");
  return 0;
}

// Draft RFC 0015: a resume function describes the locals its frame keeps as
// offsets from the frame, and no local after a suspension that ended its
// storage.
GTI_UNIT_TEST(llvm_async_debug_locations) {
  using namespace lang;
  using namespace lang::native_llvm;
  LoweredProgramBuild lowered;
  {
    const auto library = std::filesystem::path(__FILE__)
                             .parent_path()
                             .parent_path()
                             .parent_path() /
                         "stdlib";
    auto frontend =
        Frontend({.sourceDebugProfile = SourceDebugProfile::LexicalV1})
            .analyze("/tmp/gti-async-debug/main.gti", R"(
import std.async;
class Counter {
public:
  Counter(int start) : total(start) {}
  async int work(int input) mut {
    int kept = input + total;
    int fleeting = kept + 2;
    total += fleeting;
    await std::async::yield_now();
    int after = kept * 2;
    total += after;
    if (input > 0) {
      int early = input + 10;
      await std::async::yield_now();
      total += early;
      total += 1;
    }
    {
      int late = input + 20;
      await std::async::yield_now();
      total += late;
      total += 1;
    }
    return total;
  }

private:
  mut int total;
};
int main() {
  mut Counter counter{1};
  return std::async::run(counter.work(3));
}
)",
                     {library / "prelude.gti"}, {}, {library});
    require(frontend.canGenerateCode(), "invalid async debug fixture");
    auto optimized = OptimizationPipeline().run(
        OptimizationRequest{.hir = frontend.hir,
                            .mir = frontend.mir,
                            .level = OptimizationLevel::O0,
                            .target = TargetInfo::host(),
                            .nativeProof = frontend.nativeRegionProof()});
    require(optimized.valid(), "invalid async debug frames");
    lowered = LoweredProgramBuilder().build(
        frontend.program, frontend.semantics, frontend.hir,
        optimized.sourceMir(), std::move(optimized.mir),
        optimized.report.transformations, TargetInfo::host(), {},
        frontend.nativeRegionProof());
    require(lowered.valid(), "invalid async debug lowered program");
  }
  std::vector<LoweredProgramIssue> issues;
  auto input = verifiedLoweredProgram(std::move(*lowered.program), issues);
  require(input.has_value(), "unverified async debug program");
  Session session(*input, {.debugInfo = true});
  lowerScalarProgram(session, planLlvmAdmission(*input, session.options()));
  session.debugInfo()->finalize();
  require(!llvm::verifyModule(session.module(), &llvm::errs()),
          "async debug information fails verification");

  llvm::Function *resume = nullptr;
  for (auto &function : session.module())
    if (const auto *scope = function.getSubprogram();
        scope && scope->getName() == "Counter::work" &&
        function.getName().contains("resume"))
      resume = &function;
  require(resume != nullptr, "the resume function lost its source name");
  const llvm::SwitchInst *dispatch = nullptr;
  for (const auto &block : *resume)
    if (!dispatch)
      dispatch = llvm::dyn_cast<llvm::SwitchInst>(block.getTerminator());
  require(dispatch && dispatch->getNumCases() == 4,
          "the resume function lost its state dispatch");

  std::set<const llvm::BasicBlock *> afterSuspension;
  std::vector<const llvm::BasicBlock *> pending;
  for (const auto &state : dispatch->cases())
    if (state.getCaseValue()->getZExtValue() != 0)
      pending.push_back(state.getCaseSuccessor());
  while (!pending.empty()) {
    const auto *block = pending.back();
    pending.pop_back();
    if (afterSuspension.insert(block).second)
      pending.insert(pending.end(), llvm::succ_begin(block),
                     llvm::succ_end(block));
  }

  std::map<std::string, std::size_t> available;
  std::map<std::string, std::uint64_t> offsets;
  bool resumedLocal = false;
  for (auto &block : *resume) {
    const bool resumed = afterSuspension.contains(&block);
    for (auto &instruction : block)
      for (auto &record : instruction.getDbgRecordRange()) {
        auto *variable = llvm::dyn_cast<llvm::DbgVariableRecord>(&record);
        if (!variable || variable->isKillLocation())
          continue;
        const auto name = variable->getVariable()->getName().str();
        const auto operations = variable->getExpression()->getElements();
        ++available[name];
        resumedLocal |= resumed && name == "kept";
        if (name == "fleeting") {
          // Nothing uses it after its await, so it stays on the stack.
          require(!resumed, "a stack local is shown after a suspension");
          require(llvm::isa<llvm::AllocaInst>(variable->getValue()),
                  "a local that crosses no suspension left the stack");
          continue;
        }
        if (name == "after")
          continue;
        require(variable->isAddressOfVariable() &&
                    variable->getValue() == resume->getArg(0) &&
                    operations.size() == (name == "this" ? 3u : 2u) &&
                    operations[0] == llvm::dwarf::DW_OP_plus_uconst,
                "a frame local is not an offset from its frame");
        const auto [row, inserted] = offsets.emplace(name, operations[1]);
        require(row->second == operations[1], "a frame local moved");
      }
  }
  for (const char *name :
       {"this", "input", "kept", "fleeting", "after", "early", "late"})
    require(available[name] != 0, name);
  require(resumedLocal, "a frame local is not shown after a suspension");
  require(offsets.at("early") == offsets.at("late"),
          "the fixture's scopes no longer share frame storage");
  return 0;
}
