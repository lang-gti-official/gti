// The MIR verifier checks what an instruction runs, and no lifetime.
#include "../../src/compiler/mir_carrier_flow.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/optimizer.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <future>
#include <iostream>
#include <type_traits>

// The lifetime judgment replaces the loan records, not the checks of what an
// instruction runs. MIR that was changed there is refused.
GTI_UNIT_TEST(native_verification_keeps_execution_checks) {
  using namespace lang;
  int failures = 0;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const std::string text = R"gti(
class Noisy {
  mut int n = 0;
public:
  Noisy(int x) : n(x) {}
  Noisy(Noisy& other) = delete;
  Noisy(Noisy&& other) = default;
  ~Noisy() { std::println(this.n); }
  int read() { return this.n; }
};
unsafe int danger(int x) { return x; }
int divide(int x, int y) { return x / y; }
int main() {
  mut int n = 1;
  auto add = [n](int k) { return n + k; };
  unsafe { n = danger(2); }
  mut Noisy noisy{3};
  noisy = Noisy(divide(8, 2));
  return add(1) + noisy.read() + n - 8;
}
)gti";
  using Change = bool (*)(MirInstruction &);
  const std::pair<const char *, Change> changes[] = {
      {"an unsafe call without its marker",
       [](MirInstruction &i) {
         if (i.unsafeOperation != UnsafeOperationKind::DeclaredUnsafeCall)
           return false;
         i.unsafeOperation = UnsafeOperationKind::None;
         return true;
       }},
      {"a capture in another mode",
       [](MirInstruction &i) {
         if (i.operation != MirOperation::Closure ||
             i.closureCaptureModes.empty())
           return false;
         i.closureCaptureModes.front() = LambdaCaptureMode::Move;
         return true;
       }},
      {"a call that hides its callee's failure",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::Call ||
             i.definedFailure.propagation != FailurePropagationKind::DirectCall)
           return false;
         i.definedFailure.propagation = FailurePropagationKind::None;
         return true;
       }},
      {"a call without its target",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::Call || !i.functionTarget ||
             i.unsafeOperation != UnsafeOperationKind::None)
           return false;
         i.functionTarget.reset();
         return true;
       }},
      {"a replacement without its cleanup",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::CleanupBeforeAssign ||
             !i.replacementCleanup)
           return false;
         i.replacementCleanup.reset();
         return true;
       }},
      {"a returning call marked as one that never returns",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::Call || !i.functionTarget ||
             i.unsafeOperation != UnsafeOperationKind::None)
           return false;
         i.neverReturns = true;
         i.noNormalBorrowResult = true;
         return true;
       }},
  };
  {
    const auto source = Frontend().analyze(
        "execution.gti", text, {library / "prelude.gti"}, {}, {library});
    for (const auto &d : source.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    if (!source.mir.requiresNativeBorrowProof() ||
        !verifyMirProgram(source.mir).valid()) {
      std::cerr << "the unchanged program is not valid\n";
      return 1;
    }
    for (const auto &[name, change] : changes) {
      auto program = source.mir;
      bool changed = false;
      for (const auto address : enumerateMirBodyAddresses(program))
        if (auto *body = const_cast<MirBody *>(findMirBody(program, address)))
          for (auto &block : body->blocks)
            for (auto &instruction : block.instructions)
              changed = changed || change(instruction);
      const auto found = verifyMirProgram(program);
      if (!changed || found.valid()) {
        std::cerr << name << (changed ? " was accepted" : " was not made")
                  << '\n';
        ++failures;
      } else {
        std::cerr << name << ": " << found.errors.front().message << '\n';
      }
    }
  }
  return failures;
}
