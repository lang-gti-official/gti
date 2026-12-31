// The members of a union are one memory. The body verifier must find a
// conflict between them, and must assume one when it has no program to ask.
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

using namespace lang;

GTI_UNIT_TEST(union_member_borrow_forgery) {
  // `region_check_forged_union_members` asks the native check the same.
  gti_unit::useEarlierBorrowCheck("the loan walk of the body verifier");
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

// A function that nothing calls is checked and then left out of the program.
// The list of union members has to follow.
GTI_UNIT_TEST(union_members_follow_the_classes) {
  FrontendWorkMetrics metrics;
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = true;
  options.requireEntryPoint = true;
  options.workMetrics = &metrics;
  const auto source = std::filesystem::current_path() / "union-prefix.gti";
  const auto frontend = Frontend(options).analyze(source, R"gti(
union Used {
  mut int whole;
  mut uint32_t bits;
};
union Unused {
  mut int64_t whole;
  mut uint64_t bits;
};
int read(Used value) { unsafe { return value.whole; } }
int64_t skipped(Unused value) { unsafe { return value.whole; } }
int main() {
  Used value{};
  return read(value);
}
)gti");
  if (!frontend.canGenerateCode())
    throw std::runtime_error("invalid union prefix fixture");
  if (metrics.mirReachablePrefixReuses == 0)
    throw std::runtime_error("the fixture does not reach the shortened list");
  std::unordered_set<SymbolId> members;
  for (const auto &instance : frontend.mir.classInstances())
    if (instance.kind == ClassKind::Union)
      for (const auto &member : instance.declaredFields)
        members.insert(member.symbol);
  if (members.size() != 2)
    throw std::runtime_error("the fixture keeps other unions");
  if (frontend.mir.unionMembers() != members)
    return 1;
  // Both programs have to come from the same rules. What the native check
  // found about each body is added after the lowering.
  auto fresh = frontend.mir.requiresNativeBorrowProof()
                   ? MirNativeVerificationTestAccess::lower(
                         frontend.hir, frontend.failureMetadata)
                   : MirLowerer().lower(frontend.hir, frontend.failureMetadata);
  for (const auto body : enumerateMirBodyAddresses(frontend.mir))
    if (const auto *relations = frontend.mir.regionRelations(body))
      fresh.program.recordRegionRelations(body, *relations);
  return fresh.valid() && fresh.program == frontend.mir ? 0 : 2;
}
