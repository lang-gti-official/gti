// Carrier flow keeps unique cleanup recipes by type for every body in an
// analysis context. Whatever was asked before, each answer is the recipe the
// program gives for that type.
#include "../../src/compiler/mir_carrier_flow.h"
#include "gti/frontend.h"
#include "gti/mir_effects.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

GTI_UNIT_TEST(context_cleanup_types) {
  using namespace lang;
  const std::string text = "import std.memory;\n"
                           "import std.string;\n"
                           "import std.vector;\n"
                           "struct Noisy {\n"
                           "  int id;\n"
                           "  Noisy(int i) : id(i) {}\n"
                           "  ~Noisy() { std::println(this.id); }\n"
                           "};\n"
                           "struct Plain {\n"
                           "  int value;\n"
                           "  Plain(int v) : value(v) {}\n"
                           "};\n"
                           "struct Pair {\n"
                           "  Noisy first;\n"
                           "  Plain second;\n"
                           "  Pair() : first(Noisy(1)), second(Plain(2)) {}\n"
                           "};\n"
                           "int main() {\n"
                           "  Pair pair{};\n"
                           "  std::vector<Noisy> many{};\n"
                           "  std::unique_ptr<Noisy> one = "
                           "std::make_unique<Noisy>(3);\n"
                           "  std::string text{\"text\"};\n"
                           "  return pair.second.value - 2;\n"
                           "}\n";
  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto path =
      std::filesystem::temp_directory_path() / "gti-context-cleanup-types.gti";
  const auto result = Frontend().analyze(
      path, text, {standard / "prelude.gti", path},
      {{std::filesystem::weakly_canonical(path).string(), text}}, {standard});
  if (!result.canGenerateCode()) {
    std::cerr << "the program does not compile\n";
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  const auto &program = result.mir;
  // Every class instance and every field type, some with a recipe and some
  // passive, each asked twice and then in reverse.
  std::vector<SemanticType> types;
  for (const auto &owner : program.classInstances()) {
    types.push_back(owner.type);
    for (const auto &field : owner.declaredFields)
      types.push_back(field.type);
  }
  const auto distinct = types.size();
  types.insert(types.end(), types.begin(), types.end());
  types.insert(types.end(), types.rbegin(), types.rend());
  const auto recipes = mir_detail::contextCleanupTypes(program, types);
  std::size_t withRecipe = 0;
  int failures = 0;
  for (std::size_t i = 0; i < types.size(); ++i) {
    const auto fresh = mirUniqueCleanupType(program, types[i]);
    withRecipe += i < distinct && fresh && fresh->requiresActiveCleanup;
    if (recipes[i] != fresh) {
      std::cerr << "query " << i << " differs from the program's recipe\n";
      ++failures;
    }
  }
  if (withRecipe == 0 || withRecipe == distinct) {
    std::cerr << "the program needs types with and without cleanup ("
              << withRecipe << " of " << distinct << ")\n";
    ++failures;
  }
  return failures == 0 ? 0 : 1;
}
