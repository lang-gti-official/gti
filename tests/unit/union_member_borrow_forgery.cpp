// The members of a union are one memory. The body verifier must find a
// conflict between them, and must assume one when it has no program to ask.
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <algorithm>
#include <stdexcept>

using namespace lang;

GTI_UNIT_TEST(union_member_borrow_forgery) {
  const auto source = std::filesystem::current_path() / "union-members.gti";
  const auto frontend = Frontend().analyze(source, R"gti(
union Number {
  mut int whole;
  mut uint32_t bits;
};
struct Pair {
  mut int whole = 0;
  mut uint32_t bits = 0u32;
  Pair() = default;
};
int keep(mut Pair& pair) {
  int& whole = pair.whole;
  pair.bits = 2u32;
  return whole;
}
int main() {
  Number number{};
  mut Pair pair{};
  return keep(pair);
}
)gti");
  if (!frontend.canGenerateCode())
    throw std::runtime_error("invalid union member fixture");
  const auto &program = frontend.mir;
  const auto fields = [&](ClassKind kind) {
    const auto &classes = program.classInstances();
    const auto found = std::ranges::find_if(classes, [&](const auto &instance) {
      return instance.kind == kind && instance.declaredFields.size() == 2 &&
             instance.declaredFields[0].type == SemanticType::Int32 &&
             instance.declaredFields[1].type == SemanticType::UInt32;
    });
    if (found == classes.end())
      throw std::runtime_error("the fixture lost a type");
    return std::pair{found->declaredFields[0].symbol,
                     found->declaredFields[1].symbol};
  };
  const auto separate = fields(ClassKind::Struct);
  const auto shared = fields(ClassKind::Union);
  const auto found =
      std::ranges::find_if(program.functionInstances(), [&](const auto &item) {
        return std::ranges::count_if(
                   item.body.places,
                   [&](const auto &place) {
                     return !place.projections.empty() &&
                            (place.projections.back().field == separate.first ||
                             place.projections.back().field == separate.second);
                   }) >= 2 &&
               !item.body.loans.empty();
      });
  if (found == program.functionInstances().end())
    throw std::runtime_error("the fixture lost its function");
  const auto conflict = [&](const MirBody &body, const MirProgram *known) {
    const auto result = verifyMirBody(body, found->id, nullptr, known);
    return std::ranges::any_of(result.errors, [](const auto &error) {
      return error.message.find("loan") != std::string::npos ||
             error.message.find("borrow") != std::string::npos;
    });
  };
  if (!verifyMirBody(found->body, found->id, nullptr, &program).valid())
    return 1;
  if (!conflict(found->body, nullptr))
    return 2;

  auto forged = found->body;
  std::size_t replaced = 0;
  for (auto &place : forged.places)
    for (auto &part : place.projections)
      if (part.kind == MirProjectionKind::Field) {
        if (part.field == separate.first)
          part.field = shared.first;
        else if (part.field == separate.second)
          part.field = shared.second;
        else
          continue;
        ++replaced;
      }
  if (replaced < 2)
    return 3;
  return conflict(forged, &program) ? 0 : 4;
}
