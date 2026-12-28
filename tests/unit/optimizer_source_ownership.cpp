// Source sharing preserves identity and immutability without granting proof.
#include "gti/frontend.h"
#include "gti/optimizer.h"
#include "unit_test.h"
#include <iostream>
#include <memory>
#include <utility>

GTI_UNIT_TEST(optimizer_source_ownership) {
  using namespace lang;
  const auto frontend =
      Frontend().analyze("owner.gti", "int main() { return 0; }");
  if (!frontend.canGenerateCode())
    return 1;
  int failures = 0;
  const auto require = [&](bool value, const char *message) {
    if (!value) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  MirProgram input = frontend.mir;
  const auto *allocation = input.functionInstances().data();
  OptimizedProgram unique(std::move(input));
  require(unique.sourceMir().functionInstances().data() == allocation,
          "source construction copied the submitted graph");
  auto returned = std::move(unique).takeSourceMir();
  require(returned.functionInstances().data() == allocation &&
              returned == frontend.mir,
          "exclusive handback copied or changed the source");
  require(unique.sourceMir().functionInstances().empty(),
          "consumed source is not safely empty");

  {
    OptimizedProgram unpublished(frontend.mir);
    auto copy = unpublished;
    const auto *allocation = unpublished.sourceMir().functionInstances().data();
    auto taken = std::move(copy).takeSourceMir();
    require(taken.functionInstances().data() != allocation &&
                unpublished.sourceMir() == frontend.mir &&
                copy.sourceMir() == frontend.mir,
            "unpublished copies did not protect each other's source");
  }
  {
    OptimizedProgram unpublished(frontend.mir);
    std::weak_ptr<const MirProgram> observed;
    {
      auto copy = unpublished;
      observed = copy.sourceMirOwner();
    }
    const auto *allocation = unpublished.sourceMir().functionInstances().data();
    auto taken = std::move(unpublished).takeSourceMir();
    auto locked = observed.lock();
    require(locked && *locked == frontend.mir &&
                taken.functionInstances().data() != allocation,
            "publication through a destroyed copy did not freeze the source");
  }

  OptimizedProgram original(frontend.mir);
  original.mir = frontend.mir;
  std::shared_ptr<const MirProgram> retained = original.sourceMirOwner();
  const auto *retainedAllocation = retained->functionInstances().data();
  {
    auto copied = original;
    require(&copied.sourceMir() == retained.get() &&
                copied.mir.functionInstances().data() !=
                    original.mir.functionInstances().data(),
            "copy must share only source, not mutable optimized MIR");
    auto extracted = std::move(copied).takeSourceMir();
    require(extracted.functionInstances().data() != retainedAllocation &&
                extracted == *retained,
            "shared handback did not make an independent copy");
    const auto address = MirBodyAddress{
        MirBodyKind::Function, extracted.functionInstances().front().id};
    findMirBody(extracted, address)->blocks.clear();
    require(*retained == frontend.mir && original.sourceMir() == frontend.mir,
            "changing a returned copy changed shared source");
  }
  std::weak_ptr<const MirProgram> weak = retained;
  retained.reset();
  auto extracted = std::move(original).takeSourceMir();
  const auto locked = weak.lock();
  require(locked && *locked == frontend.mir &&
              extracted.functionInstances().data() != retainedAllocation,
          "published weak observer saw extraction change its snapshot");

  OptimizedProgram moved(std::move(original));
  require(moved.sourceMir() == frontend.mir &&
              original.sourceMir() == frontend.mir,
          "moving left source access absent or changed");
  OptimizedProgram assigned;
  assigned = std::move(moved);
  require(assigned.sourceMir() == frontend.mir &&
              moved.sourceMir() == frontend.mir,
          "move assignment lost source ownership");
  original = OptimizedProgram(frontend.mir);
  require(original.sourceMir() == frontend.mir,
          "moved-from source cannot be reassigned");

  std::shared_ptr<const MirProgram> survivor;
  {
    OptimizedProgram temporary(frontend.mir);
    survivor = temporary.sourceMirOwner();
  }
  require(survivor && *survivor == frontend.mir,
          "source owner did not outlive the optimizer result");
  return failures;
}
