// The members of a union are one memory, and the program lists them.
// `region_check_forged_union_members` asks the lifetime check for a conflict
// between them.
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <stdexcept>
#include <unordered_set>

using namespace lang;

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
  // What the lifetime check found about each body is added after the lowering.
  auto fresh = MirLowerer().lower(frontend.hir, frontend.failureMetadata);
  for (const auto body : enumerateMirBodyAddresses(frontend.mir))
    if (const auto *relations = frontend.mir.regionRelations(body))
      fresh.program.recordRegionRelations(body, *relations);
  return fresh.valid() && fresh.program == frontend.mir ? 0 : 2;
}
