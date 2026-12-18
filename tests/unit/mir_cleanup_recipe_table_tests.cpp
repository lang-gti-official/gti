// A cleanup-recipe table answers each type with the recipe its program gives,
// whatever it was asked before, and keeps one answer per type.
#include "gti/frontend.h"
#include "gti/mir_effects.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

GTI_UNIT_TEST(mir_cleanup_recipe_table) {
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
                           "  Noisy row[2] = {Noisy(4), Noisy(5)};\n"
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
  const auto path = std::filesystem::temp_directory_path() /
                    "gti-mir-cleanup-recipe-table.gti";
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
  // Every class instance, field and dropped value type, some with a recipe
  // and some passive, each asked twice and then in reverse.
  std::vector<SemanticType> types;
  for (const auto &owner : program.classInstances()) {
    types.push_back(owner.type);
    for (const auto &field : owner.declaredFields)
      types.push_back(field.type);
  }
  for (const auto &function : program.functionInstances())
    for (const auto &obligation : function.body.dropObligations)
      types.push_back(obligation.dropType.type);
  const auto distinct = types.size();
  // Inserting a vector's own range into it is undefined, so copy it first.
  const auto once = types;
  types.insert(types.end(), once.begin(), once.end());
  types.insert(types.end(), once.rbegin(), once.rend());
  MirCleanupRecipes table(program);
  int failures = 0;
  if (!table.boundTo(program)) {
    std::cerr << "the table is not bound to its program\n";
    ++failures;
  }
  std::vector<const std::optional<MirDropType> *> first(distinct, nullptr);
  std::size_t withRecipe = 0, arrays = 0;
  for (std::size_t i = 0; i < types.size(); ++i) {
    const auto &answer = table(types[i]);
    const auto fresh = mirUniqueCleanupType(program, types[i]);
    if (answer != fresh) {
      std::cerr << "query " << i << " differs from the program's recipe\n";
      ++failures;
    }
    if (i < distinct) {
      first[i] = &answer;
      withRecipe += fresh && fresh->requiresActiveCleanup;
      arrays += fresh && fresh->fixedArray.has_value();
    } else if (i < 2 * distinct && first[i - distinct] != &answer) {
      std::cerr << "query " << i << " was derived again\n";
      ++failures;
    }
  }
  if (withRecipe == 0 || withRecipe == distinct || arrays == 0) {
    std::cerr << "the program needs types with and without cleanup and a "
                 "fixed array ("
              << withRecipe << " of " << distinct << ", " << arrays
              << " arrays)\n";
    ++failures;
  }
  return failures == 0 ? 0 : 1;
}
