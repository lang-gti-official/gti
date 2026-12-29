#include "llvm_backend_test_support.h"
#include "mir_test_fixture.h"
#include "native_check_test_support.h"

using namespace gti_test::mir_fixture;

int main() {
  const auto path = std::filesystem::path(__FILE__).parent_path() /
                    "fixtures/nested_guarded_expected.gti";
  std::ifstream input(path);
  expect(input.good(), "nested guarded owner fixture exists");
  const std::string source{std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>()};
  const auto frontend = analyzeWithStandardLibrary(path.string(), source);
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMirProgram(frontend).valid(),
         "nested guarded owner forwarding has valid MIR");
  if (!frontend.canGenerateCode())
    return 1;
  const lang::MirClassInstance *leaf = nullptr;
  const lang::MirClassInstance *owner = nullptr;
  const lang::MirFunctionInstance *factory = nullptr;
  for (const auto &item : frontend.hir.classInstances()) {
    if (!item.source)
      continue;
    if (item.source->name().lexeme == "Leaf")
      leaf = frontend.mir.findClassInstance(item.id);
    if (item.source->name().lexeme == "Envelope")
      owner = frontend.mir.findClassInstance(item.id);
  }
  for (const auto &item : frontend.hir.functionInstances())
    if (item.source && item.source->name().lexeme == "make_envelope")
      factory = frontend.mir.findFunctionInstance(item.id);
  expect(leaf && owner && factory, "fixture retains exact classes and factory");
  if (!leaf || !owner || !factory)
    return 1;
  expect(leaf->destructor && leaf->requiresActiveDropState &&
             !owner->destructor && !owner->requiresActiveDropState &&
             owner->requiresActiveCleanup &&
             owner->moveConstructor == lang::SpecialMemberStatus::Generated,
         "generated parent delegates moved-from disarming to guarded leaf");
  expect(!lang::mirTypeMoveIsDefinedFailureFree(frontend.mir, owner->type) &&
             lang::mirTypeRelocationIsDefinedFailureFree(frontend.mir,
                                                         owner->type),
         "relocation proves guarded transfer without pretending cleanup is "
         "passive");
  // The factory returns the guarded owner as an ordinary source class result
  // placed in the caller's output; the shipped backend lowers its generated
  // moves (which transfer, then retire, the leaf's active-drop state).
  std::string error;
  expect(factory->returnType.kind == lang::SemanticType::Class &&
             factory->returnType.arguments.size() == 2 &&
             factory->returnType.arguments.front() == owner->type &&
             gti_test::llvmEmits(frontend, lang::OptimizationLevel::O0,
                                 lang::TargetInfo::host(), &error),
         "ordinary source result placement admits exact nested guarded "
         "owner: " +
             error);
  for (int mutation = 0; mutation != 7; ++mutation) {
    auto malformed = frontend.mir;
    auto *changedLeaf = const_cast<lang::MirClassInstance *>(
        malformed.findClassInstance(leaf->id));
    auto *changedOwner = const_cast<lang::MirClassInstance *>(
        malformed.findClassInstance(owner->id));
    if (mutation == 0)
      changedLeaf->requiresActiveDropState = false;
    if (mutation == 1)
      changedLeaf->destructorStatus = lang::SpecialMemberStatus::Generated;
    if (mutation == 2)
      changedLeaf->moveConstructor = lang::SpecialMemberStatus::Deleted;
    if (mutation == 3)
      changedOwner->moveConstructor = lang::SpecialMemberStatus::Deleted;
    if (mutation == 4)
      changedLeaf->declaredFields.front().type = owner->type;
    if (mutation == 5)
      changedLeaf->unionLayout.emplace();
    if (mutation == 6)
      changedOwner->abstract = true;
    if (mutation != 6)
      expect(
          !lang::mirTypeRelocationIsDefinedFailureFree(malformed, owner->type),
          "relocation rejects missing guards, non-generated moves, cycles and "
          "unions");
    expect(!gti_test::verifyMirProgram(malformed).valid(),
           "source result verification independently rejects malformed nested "
           "owner proof");
  }
  return failures ? 1 : 0;
}
