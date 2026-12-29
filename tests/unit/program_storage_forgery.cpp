// Forged MIR cannot hide or invent a global's type cleanup requirement.
#include "../native_check_test_support.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <iostream>
#include <string>

GTI_UNIT_TEST(program_storage_cleanup_forgery) {
  const auto frontend =
      lang::Frontend().analyze("program-storage-forgery.gti", R"(
class Owner {
public:
  Owner() {}
  ~Owner() {}
};
Owner root{};
int main() { return 0; }
)");
  if (!frontend.canGenerateCode() || !frontend.mirValid ||
      !gti_test::verifyMirProgram(frontend).valid()) {
    std::cerr << "valid owning-global fixture failed" << std::endl;
    return 1;
  }
  auto forged = frontend.mir;
  auto &plan = const_cast<lang::MirProgramInitializationPlan &>(
      forged.programInitializationPlan());
  if (plan.steps.size() != 1 || !plan.steps.front().requiresActiveCleanup)
    return 2;
  plan.steps.front().requiresActiveCleanup = false;
  const auto result = gti_test::verifyMirProgram(forged);
  for (const auto &error : result.errors)
    if (error.message == "program-initialization step omits required cleanup")
      return 0;
  std::cerr << "erased cleanup obligation was not rejected by its storage proof"
            << std::endl;
  return 3;
}

GTI_UNIT_TEST(program_storage_passive_cleanup_forgery) {
  const char *fixtures[] = {
      "int root = 1;",
      "int root[2] = {1, 2};",
      R"(struct Passive { int value; Passive(int v) : value(v) {} }; Passive root{1};)",
      "enum class Mode { ready, idle }; Mode root = Mode::ready;",
      "class Registry { public: static int root = 1; };",
  };
  for (const char *fixture : fixtures) {
    const auto frontend = lang::Frontend().analyze(
        "program-storage-passive-forgery.gti",
        std::string(fixture) + "\nint main() { return 0; }\n");
    if (!frontend.canGenerateCode() || !frontend.mirValid ||
        !gti_test::verifyMirProgram(frontend).valid()) {
      std::cerr << "valid passive-global fixture failed: " << fixture
                << std::endl;
      for (const auto &diagnostic : frontend.diagnostics)
        std::cerr << diagnostic.code << ": " << diagnostic.message << std::endl;
      return 1;
    }
    auto forged = frontend.mir;
    auto &plan = const_cast<lang::MirProgramInitializationPlan &>(
        forged.programInitializationPlan());
    if (plan.steps.size() != 1 || plan.steps.front().requiresActiveCleanup)
      return 2;
    plan.steps.front().requiresActiveCleanup = true;
    const auto result = gti_test::verifyMirProgram(forged);
    bool rejected = false;
    for (const auto &error : result.errors)
      rejected |= error.message ==
                  "program-initialization step claims unneeded cleanup";
    if (!rejected) {
      std::cerr << "invented cleanup obligation was not rejected: " << fixture
                << std::endl;
      return 3;
    }
  }
  return 0;
}

GTI_UNIT_TEST(program_storage_terminal_cleanup_forgery) {
  const char *fixtures[] = {
      R"(
[[noreturn]] int die() { while (true) {} }
int terminal = die();
int unreached = 1;
)",
      R"(
class Owner { public: Owner() {} ~Owner() {} };
[[noreturn]] Owner die() { while (true) {} }
Owner terminal = die();
Owner unreached{};
)",
  };
  for (const char *fixture : fixtures) {
    const auto frontend = lang::Frontend().analyze(
        "program-storage-terminal-forgery.gti",
        std::string(fixture) + "\nint main() { return 0; }\n");
    if (!frontend.canGenerateCode() || !frontend.mirValid ||
        !gti_test::verifyMirProgram(frontend).valid()) {
      std::cerr << "valid terminal-global fixture failed: " << fixture
                << std::endl;
      for (const auto &diagnostic : frontend.diagnostics)
        std::cerr << diagnostic.code << ": " << diagnostic.message << std::endl;
      return 1;
    }
    const auto &original = frontend.mir.programInitializationPlan();
    if (original.steps.size() != 2 || original.terminalStep != 1)
      return 2;
    for (std::size_t index = 0; index < original.steps.size(); ++index) {
      auto forged = frontend.mir;
      auto &plan = const_cast<lang::MirProgramInitializationPlan &>(
          forged.programInitializationPlan());
      const bool active = plan.steps[index].requiresActiveCleanup;
      plan.steps[index].requiresActiveCleanup = !active;
      const auto result = gti_test::verifyMirProgram(forged);
      bool rejected = false;
      for (const auto &error : result.errors)
        rejected |=
            error.message ==
            (active ? "program-initialization step omits required cleanup"
                    : "program-initialization step claims unneeded cleanup");
      if (!rejected) {
        std::cerr << "terminal/unreached cleanup claim was not rejected"
                  << std::endl;
        return 3;
      }
    }
  }
  return 0;
}
