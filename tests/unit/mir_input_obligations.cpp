// A well-formed identity can still violate its reference or input contract.
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <iostream>

GTI_UNIT_TEST(mir_input_obligations) {
  using namespace lang;
  const auto source = Frontend().analyze("mir-input.gti", R"gti(
int read(int& n) { return n; }
int main() {
  int owner = 4;
  int& link = owner;
  return read(link);
}
)gti");
  if (!source.canGenerateCode())
    return 1;
  bool init = false, call = false;
  for (const auto &function : source.mir.functionInstances()) {
    auto body = function.body;
    for (auto &block : body.blocks)
      for (auto &instruction : block.instructions) {
        const auto rejected = [&](std::string_view detail) {
          const auto result = verifyMirBody(body, function.id);
          for (const auto &error : result.errors) {
            if (error.owner == function.id && error.block == block.id &&
                error.instruction == instruction.id &&
                error.obligation() == MirVerificationObligation::Structure &&
                error.message.find(detail) != std::string::npos)
              return true;
            std::cerr << error.message << '\n';
          }
          return false;
        };
        if (instruction.operands.size() != 1)
          continue;
        auto &operand = instruction.operands.front();
        if (instruction.kind == MirInstructionKind::Initialize &&
            operand.kind == MirOperandKind::Loan && operand.place) {
          const auto address = operand.place;
          operand.place = 0;
          init = rejected("reference initializer requires an address");
          operand.place = address;
        }
        if (instruction.kind == MirInstructionKind::CallInput &&
            instruction.callInputKind == HirCallInputKind::ReadBorrow) {
          const auto type = instruction.info.type;
          instruction.info.type = SemanticType::Void;
          call = rejected("input type does not match its parameter");
          instruction.info.type = type;
        }
      }
    if (!verifyMirBody(body, function.id).valid())
      return 2;
  }
  return (init ? 0 : 4) | (call ? 0 : 8);
}
