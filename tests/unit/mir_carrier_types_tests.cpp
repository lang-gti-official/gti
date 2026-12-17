// Whether a type's cleanup observes what it carries is decided once per type
// for a body. Asking again, or in another order, gives the first answer, and
// the answers follow cleanup through owned fields, bases and type arguments
// but not through references.
#include "../../src/compiler/mir_carrier_types.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {
using namespace lang;

// The instance of a class by name; for a generic one, by its one argument.
const HirClassInstance *instance(const FrontendResult &result,
                                 const std::string &name,
                                 const SemanticType *argument = nullptr) {
  for (const auto &candidate : result.hir.classInstances())
    if (candidate.source && candidate.source->name().lexeme == name &&
        (argument ? candidate.typeArguments.size() == 1 &&
                        candidate.typeArguments.front() == *argument
                  : candidate.typeArguments.empty()))
      return &candidate;
  return nullptr;
}
} // namespace

GTI_UNIT_TEST(mir_carrier_types) {
  const std::string text = "import std.string;\n"
                           "import std.vector;\n"
                           "struct Label {\n"
                           "  mut std::string_view text;\n"
                           "  Label(std::string_view t) : text(t) {}\n"
                           "  ~Label() { std::println(this.text); }\n"
                           "};\n"
                           "struct Plain {\n"
                           "  int value;\n"
                           "  Plain(int v) : value(v) {}\n"
                           "};\n"
                           "struct Owning {\n"
                           "  Label label;\n"
                           "  Owning(std::string_view t) : label(Label(t)) {}\n"
                           "};\n"
                           "struct Pointing {\n"
                           "  Label& label;\n"
                           "  Pointing(Label& l) : label(l) {}\n"
                           "};\n"
                           "struct Shelf {\n"
                           "  mut std::vector<Label> labels;\n"
                           "  Shelf() : labels(std::vector<Label>()) {}\n"
                           "};\n"
                           "struct Box<T> {\n"
                           "  T value;\n"
                           "  Box(T v) : value(std::move(v)) {}\n"
                           "};\n"
                           "int main() {\n"
                           "  std::string owner{\"text\"};\n"
                           "  Label label{owner.view()};\n"
                           "  Plain plain{1};\n"
                           "  Owning owning{owner.view()};\n"
                           "  Pointing pointing{label};\n"
                           "  Box<Plain> plainBox{Plain(2)};\n"
                           "  Box<Label> labelBox{Label(owner.view())};\n"
                           "  Shelf shelf{};\n"
                           "  std::vector<Plain> plains{};\n"
                           "  return plain.value + plainBox.value.value - 3;\n"
                           "}\n";
  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto path =
      std::filesystem::temp_directory_path() / "gti-mir-carrier-types.gti";
  const auto result = Frontend().analyze(
      path, text, {standard / "prelude.gti", path},
      {{std::filesystem::weakly_canonical(path).string(), text}}, {standard});
  if (!result.canGenerateCode()) {
    std::cerr << "the program does not compile\n";
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  const auto *labelClass = instance(result, "Label");
  const auto *plainClass = instance(result, "Plain");
  const auto *owning = instance(result, "Owning");
  const auto *pointing = instance(result, "Pointing");
  const auto *shelf = instance(result, "Shelf");
  if (!labelClass || !plainClass || !owning || !pointing || !shelf) {
    std::cerr << "a class instance is missing\n";
    return 1;
  }
  const auto label = labelClass->type;
  const auto plain = plainClass->type;
  const auto *labelBox = instance(result, "Box", &label);
  const auto *plainBox = instance(result, "Box", &plain);
  const auto *labels = instance(result, "vector", &label);
  const auto *plains = instance(result, "vector", &plain);
  if (!labelBox || !plainBox || !labels || !plains) {
    std::cerr << "a Box instance is missing\n";
    return 1;
  }
  struct Expected {
    const char *name;
    SemanticType type;
    bool observing;
  };
  const std::vector<Expected> expected{
      {"Label", label, true},
      {"Plain", plain, false},
      {"Owning", owning->type, true},
      {"Pointing", pointing->type, false},
      {"Box<Label>", labelBox->type, true},
      {"Box<Plain>", plainBox->type, false},
      // Out-of-line storage: not bound itself, but destroys its elements.
      {"std::vector<Label>", labels->type, true},
      {"std::vector<Plain>", plains->type, false},
      {"Shelf", shelf->type, true},
  };
  int failures = 0;
  const auto check = [&](const char *what, bool actual, bool wanted) {
    if (actual != wanted) {
      std::cerr << what << ": got " << actual << ", wanted " << wanted << '\n';
      ++failures;
    }
  };
  mir_detail::MirCarrierTypes forward(result.hir);
  for (int round = 0; round < 2; ++round) {
    check("Label is lifecycle-bound", forward.lifecycleBound(label), true);
    check("Plain is not lifecycle-bound", forward.lifecycleBound(plain), false);
    check("std::vector<Label> is not lifecycle-bound",
          forward.lifecycleBound(labels->type), false);
    for (const auto &entry : expected)
      check(entry.name, forward.observing(entry.type), entry.observing);
  }
  mir_detail::MirCarrierTypes backward(result.hir);
  for (auto entry = expected.rbegin(); entry != expected.rend(); ++entry)
    check(entry->name, backward.observing(entry->type), entry->observing);
  check("Plain is not lifecycle-bound after the walk",
        backward.lifecycleBound(plain), false);
  return failures == 0 ? 0 : 1;
}
