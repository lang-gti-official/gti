// A getter's text may be lent to a call without a loan only if the MIR proves
// that no owner stands behind it: the text comes from one named field, and that
// field holds none. Without either fact the verifier refuses the program. With
// the lifetime check the text may have an owner, but the field must be named.
#include "../compiler_test_fixture.h"
#include "../verified_mir_test_access.h"
#include "gti/mir_editor.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <algorithm>
#include <string_view>

namespace {
template <class Function>
void eachInstruction(const lang::MirBody &body, Function function) {
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions)
      function(const_cast<lang::MirInstruction &>(instruction));
}

bool refusesTheArgument(const lang::MirProgram &program) {
  const auto result = lang::verifyMirProgram(program);
  return std::any_of(result.errors.begin(), result.errors.end(),
                     [](const auto &error) {
                       return error.message.find("temporary argument input") !=
                              std::string::npos;
                     });
}
} // namespace

GTI_UNIT_TEST(ownerless_receiver_text) {
  const auto result = lang::Frontend().analyze("getter.gti", R"(
import std.string;
import std.string_view;
class Keep {
public:
  std::string_view text;
  Keep(std::string_view text) : text(text) {}
  std::string_view get() { return this.text; }
};
int size(std::string_view& text) { return int(text.size()); }
int take(std::string_view text) { return 3; }
int main() {
  std::string owner{"abc"};
  std::string_view owned = owner.view();
  int taken = take(owned);
  Keep keep{"abcd"};
  return size(keep.get()) + taken - 7;
}
)",
                                               {standardLibraryPrelude()}, {},
                                               {standardLibraryRoot()});
  if (!result.canGenerateCode() || !lang::verifyMirProgram(result.mir).valid())
    return 1;

  // The getter's one text field, and the calls that take its text.
  const lang::MirFunctionInstance *getter = nullptr;
  const lang::MirFunctionInstance *caller = nullptr;
  lang::HirValueId construction = 0;
  for (const auto &function : result.mir.functionInstances())
    eachInstruction(function.body, [&](const auto &instruction) {
      if (instruction.kind != lang::MirInstructionKind::Call ||
          instruction.loan || instruction.borrowFields.size() != 1 ||
          !instruction.receiver || !instruction.functionTarget ||
          function.returnType != lang::SemanticType::Int32)
        return;
      getter = result.mir.findFunctionInstance(*instruction.functionTarget);
      caller = &function;
    });
  if (!getter || !caller)
    return 2;

  // Without the field, the text could be of the receiver's own storage.
  auto unnamed = result.mir;
  const_cast<lang::MirFunctionInstance *>(
      unnamed.findFunctionInstance(getter->id))
      ->returnBorrowFields.clear();
  for (const auto &function : unnamed.functionInstances())
    eachInstruction(function.body, [&](auto &instruction) {
      if (instruction.functionTarget == getter->id)
        instruction.borrowFields.clear();
    });
  if (!refusesTheArgument(unnamed))
    return 3;

  // The field holds text of a local string.
  auto ownedText = result.mir;
  auto &body = const_cast<lang::MirFunctionInstance *>(
                   ownedText.findFunctionInstance(caller->id))
                   ->body;
  std::optional<lang::MirOperand> owned;
  eachInstruction(body, [&](const auto &instruction) {
    if (instruction.kind == lang::MirInstructionKind::Construct &&
        instruction.info.type.kind == lang::SemanticType::Class &&
        instruction.parameterTypes ==
            std::vector<lang::SemanticType>{lang::SemanticType::StringView})
      construction = instruction.callSite;
    if (instruction.kind == lang::MirInstructionKind::Load &&
        instruction.info.type == lang::SemanticType::StringView && !owned)
      owned = lang::MirOperand{.kind = lang::MirOperandKind::Value,
                               .value = *instruction.result,
                               .type = instruction.info.type};
  });
  bool replaced = false;
  eachInstruction(body, [&](auto &instruction) {
    if (instruction.kind == lang::MirInstructionKind::CallInput && owned &&
        instruction.callSite == construction && construction != 0) {
      instruction.operands.front() = *owned;
      replaced = true;
    }
  });
  if (!replaced || !lang::rebuildMirValueUses(body))
    return 4;
  // The lifetime check follows the text to its string, which lives long enough.
  if (refusesTheArgument(ownedText) == ownedText.requiresNativeBorrowProof())
    return 5;
  return 0;
}
