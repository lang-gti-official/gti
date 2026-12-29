// A getter's text needs no loan if it comes from a field of a parameter, since
// the caller owns it. The verifier must not extend that to text that comes from
// a local object, or to a call whose contract names no field.
#include "../../src/compiler/mir_verification_queries.h"
#include "../compiler_test_fixture.h"
#include "../native_check_test_support.h"
#include "gti/mir_editor.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <algorithm>
#include <functional>

namespace {
void eachInstruction(
    const lang::MirProgram &program, lang::HirFunctionInstanceId id,
    const std::function<void(lang::MirBody &, lang::MirInstruction &)> &visit) {
  auto &body =
      const_cast<lang::MirFunctionInstance *>(program.findFunctionInstance(id))
          ->body;
  for (auto &block : body.blocks)
    for (auto &instruction : block.instructions)
      visit(body, instruction);
}
bool readsCallerText(const lang::MirProgram &program,
                     lang::HirFunctionInstanceId id) {
  bool found = false;
  eachInstruction(program, id, [&](auto &body, auto &instruction) {
    found |= lang::mir_detail::callerTextResult(body, instruction);
  });
  return found;
}
bool isTextCall(const lang::MirInstruction &instruction) {
  return instruction.kind == lang::MirInstructionKind::Call &&
         instruction.info.type == lang::SemanticType::StringView &&
         instruction.receiver && instruction.borrowFields.size() == 1;
}
} // namespace

GTI_UNIT_TEST(caller_text_getter) {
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
int measure(Keep& keep) {
  std::string owner{"abc"};
  Keep local{owner.view()};
  return size(keep.get()) + int(local.text.size());
}
int main() {
  Keep keep{"abcd"};
  return measure(keep) - 7;
}
)",
                                               {standardLibraryPrelude()}, {},
                                               {standardLibraryRoot()});
  if (!result.canGenerateCode() || !gti_test::verifyMirProgram(result).valid())
    return 1;

  lang::HirFunctionInstanceId measure = 0;
  for (const auto &function : result.mir.functionInstances())
    eachInstruction(result.mir, function.id, [&](auto &, auto &instruction) {
      if (isTextCall(instruction) && !function.owner &&
          function.parameterTypes.size() == 1)
        measure = function.id;
    });
  if (measure == 0 || !readsCallerText(result.mir, measure))
    return 2;

  // The receiver is the local object, whose text belongs to a local string.
  auto fromLocal = result.mir;
  bool changed = false;
  eachInstruction(fromLocal, measure, [&](auto &body, auto &instruction) {
    if (instruction.kind != lang::MirInstructionKind::CallInput ||
        instruction.callInputRole != lang::MirCallInputRole::Receiver ||
        instruction.operands.size() != 1)
      return;
    const auto *source = body.findPlace(instruction.operands.front().place);
    if (!source || !source->initiallyAvailable)
      return;
    for (const auto &place : body.places)
      if (place.root == lang::MirPlaceRootKind::Binding &&
          place.projections.empty() && !place.initiallyAvailable &&
          place.type == source->type) {
        instruction.operands.front().place = place.id;
        changed = true;
      }
  });
  if (!changed)
    return 3;
  if (readsCallerText(fromLocal, measure) ||
      gti_test::verifyMirProgram(fromLocal).valid())
    return 4;

  // The call no longer says which field the text comes from.
  auto unnamed = result.mir;
  eachInstruction(unnamed, measure, [&](auto &, auto &instruction) {
    if (isTextCall(instruction))
      instruction.borrowFields.clear();
  });
  if (readsCallerText(unnamed, measure) ||
      gti_test::verifyMirProgram(unnamed).valid())
    return 5;
  return 0;
}
