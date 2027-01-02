// The helper that asks what stops a changed program must see a change of code
// that nothing calls, or "the same code" would say nothing.
#include "forged_mir.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>

GTI_UNIT_TEST(forged_mir_sees_uncalled_code) {
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const auto built =
      lang::Frontend().analyze("forged-mir.gti", R"gti(
import std.async;
int plain(int left, int right) { return right; }
async int32_t later(int32_t left, int32_t right) {
  await std::async::yield_now();
  return right;
}
class Object {
public:
  Object() {}
  int member(int left, int right) { return right; }
};
int main() {
  auto closure = [](int left, int right) { return right; };
  return 0;
}
)gti",
                               {library / "prelude.gti"}, {}, {library});
  if (!built.canGenerateCode()) {
    for (const auto &one : built.diagnostics)
      std::cerr << one.code << ": " << one.message << '\n';
    return 1;
  }
  gti_test::ForgedMir gates(built);
  if (gates.gate(built.mir) != gti_test::ForgedGate::Unchanged)
    return 2;
  int failures = 0;
  std::size_t changed = 0;
  const auto swapped = [&](lang::MirBodyAddress address,
                           const std::vector<lang::HirBindingId> &parameters) {
    if (parameters.size() != 2)
      return;
    auto forged = built.mir;
    auto &body = *lang::findMirBody(forged, address);
    const auto placeOf = [&](lang::HirBindingId binding) {
      for (const auto &place : body.places)
        if (place.root == lang::MirPlaceRootKind::Binding &&
            place.binding == binding && place.projections.empty())
          return place.id;
      return lang::MirPlaceId{0};
    };
    const auto left = placeOf(parameters[0]), right = placeOf(parameters[1]);
    bool found = false;
    for (auto &block : body.blocks) {
      for (auto &instruction : block.instructions)
        for (auto &operand : instruction.operands)
          if (left != 0 && right != 0 && operand.place == right) {
            operand.place = left;
            found = true;
          }
      if (left != 0 && right != 0 && block.terminator.value &&
          block.terminator.value->place == right) {
        block.terminator.value->place = left;
        found = true;
      }
    }
    if (!found)
      return;
    ++changed;
    const auto gate = gates.gate(forged);
    if (gate != gti_test::ForgedGate::Effect) {
      std::cerr << "body " << address.owner << ": " << gti_test::nameOf(gate)
                << '\n';
      ++failures;
    }
  };
  const auto named = [&](const auto &instance, std::string_view name) {
    const auto *info = built.semantics.findFunction(instance.declaration);
    return info && info->declaration &&
           info->declaration->name().lexeme == name;
  };
  for (const auto &function : built.mir.functionInstances())
    if (named(function, "plain") || named(function, "later") ||
        named(function, "member"))
      swapped({lang::MirBodyKind::Function, function.id},
              function.parameterBindings);
  for (const auto &lambda : built.mir.lambdaInstances())
    if (lambda.parameterBindings.size() == 2)
      swapped({lang::MirBodyKind::Lambda, lambda.id}, lambda.parameterBindings);
  if (changed < 4) {
    std::cerr << "only " << changed << " bodies changed\n";
    ++failures;
  }
  return failures;
}
