// Relocation, reordering and body edits preserve overload and concrete owner
// identities across processes.
#include "../lowered_program_test_support.h"
#include "gti/driver/process.h"
#include "gti/frontend.h"
#include "gti/instance_identities.h"
#include "gti/llvm_backend.h"
#include "unit_test.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <set>
#include <utility>

GTI_UNIT_TEST(persistent_instance_identities) {
  using namespace lang;
  if (argc == 1) {
    const auto child = [&](const char *mode) {
      return driver::invokeProcess(
          {std::filesystem::absolute(argv[0]).string(), mode},
          {.captureSuccessfulOutput = true,
           .timeout = std::chrono::seconds(30)});
    };
    const auto first = child("initial"), second = child("relocated");
    if (!first.succeeded() || !second.succeeded() || first.output.empty() ||
        first.output != second.output) {
      std::cerr << "Original and relocated instance sets differ or failed:\n"
                << first.output << "\n"
                << second.output;
      return 1;
    }
    return 0;
  }
  const bool moved = std::string_view(argv[1]) == "relocated";
  std::string code = R"gti(
struct Box<T> {
  T value;
  Box(T x) : value(x) {}
  ~Box() {}
  T read() { return value; }
};
int take(int x) { return x; }
int take(bool x) { return x ? 1 : 0; }
T echo<T>(T x) { return x; }
int main() {
  Box<int> n{2};
  Box<bool> b{true};
  auto a = [](int v) -> int { return v + 1; };
  auto c = [](int v) -> int { return v - 1; };
  return a(c(take(echo(n.read())))) + take(echo(b.read())) - 3;
}
)gti";
  if (moved) {
    code.insert(0, "int unrelated(int x) { return x; }\n");
    code.replace(code.find("n{2}"), 4, "n{unrelated(2)}");
    code.replace(code.find("v + 1"), 5, "v + 7");
  }
  const auto result = Frontend().analyze(
      moved ? "/second/location/app.gti" : "/first/app.gti", code);
  if (!result.canGenerateCode()) {
    for (const auto &d : result.diagnostics)
      std::cerr << d.message << "\n";
    return 1;
  }
  const auto &hir = result.hir;
  const auto lowered = gti_test::lowerOptimizedProgram(result);
  const auto &ids = lowered.instanceIdentities();
  const auto ir = LlvmBackend({.textualIr = true}).generate(lowered).contents;
  std::set<std::string> keys;
  auto check = [&](const auto &items, std::size_t minimum, const char *name) {
    if (items.size() < minimum) {
      std::cerr << "too few " << name << "\n";
      return false;
    }
    for (const auto &key : items)
      if (key.size() != 64 || !keys.insert(key).second) {
        std::cerr << "missing or duplicate " << name << "\n";
        return false;
      }
    return true;
  };
  std::vector<std::string> functions;
  for (auto &f : hir.functionInstances()) {
    const auto *decl = result.semantics.findFunction(f.declaration);
    if (decl &&
        (decl->qualifiedName == "main" || decl->qualifiedName == "echo" ||
         decl->qualifiedName == "take" ||
         decl->qualifiedName.ends_with("::read")))
      functions.push_back(ids.functions.at(f.id - 1));
  }
  if (!check(ids.classes, 2, "class") || !check(functions, 7, "function") ||
      !check(ids.constructors, 2, "constructor") ||
      !check(ids.destructors, 2, "destructor") ||
      !check(ids.lambdas, 2, "lambda"))
    return 1;
  for (const auto *group : {&std::as_const(functions), &ids.constructors,
                            &ids.destructors, &ids.lambdas})
    for (const auto &key : *group)
      if (ir.find("s1_" + key + "(") == std::string::npos) {
        std::cerr << "missing native definition for " << key << "\n";
        return 1;
      }
  for (auto &key : keys)
    std::cout << key << '\n';
  return 0;
}

// A concrete signature alone cannot distinguish these two generic patterns.
GTI_UNIT_TEST(persistent_instance_parameter_patterns) {
  using namespace lang;
  auto identity = [](std::string params) {
    const auto frontend = Frontend().analyze(
        "pattern.gti",
        "int pick<T>(" + params +
            ") { return 0; } int main(){return pick<int>(1,2);}");
    if (!frontend.canGenerateCode())
      return std::string{};
    const auto &hir = frontend.hir;
    const auto keys = persistentInstanceIdentities(frontend.semantics, hir);
    for (const auto &f : hir.functionInstances())
      if (frontend.semantics.findFunction(f.declaration)->qualifiedName ==
          "pick")
        return keys.functions.at(f.id - 1);
    return std::string{};
  };
  const auto left = identity("T x, int y");
  const auto right = identity("int x, T y");
  return !left.empty() && !right.empty() && left != right &&
                 left == identity("T a, int b")
             ? 0
             : 1;
}
