// Edit detection reuses the source grammar selected by the actual loader.
#include "../../src/driver/source_changes.h"
#include "unit_test.h"

#include <iostream>
#include <string>
#include <vector>

GTI_UNIT_TEST(source_changes_selected_procedural_groups) {
  using namespace lang::driver::detail;
  const std::string source =
      "int helper() { return 1; }\n"
      "int main() { return view! { <p class=\"px-4\">Café ·</p> } + "
      "helper(); }\n";
  const auto brace = source.find("view! {") + std::string("view! ").size();
  const std::vector<std::size_t> groups{brace};
  const auto before = readSource(source, "source_groups.gti", groups);
  const std::vector<std::size_t> invalidGroups{brace + 1};
  if (!before || readSource(source, "source_groups.gti") ||
      readSource(source, "source_groups.gti", invalidGroups)) {
    std::cerr << "The edit lexer did not require the selected brace.\n";
    return 1;
  }
  auto changed = source;
  changed.replace(changed.find("px-4"), 4, "px-5");
  const auto after = readSource(changed, "source_groups.gti", groups);
  const auto edit =
      after ? compareSources(*before, source, *after, changed) : std::nullopt;
  if (!edit || edit->edited.size() != 1 || !edit->added.empty() ||
      !edit->removed.empty()) {
    std::cerr << "A source-input style edit did not remain a body edit.\n";
    return 1;
  }

  const std::string ordinary = "int main() { return view! { 3 }; }\n";
  const auto ordinaryBrace =
      ordinary.find("view! {") + std::string("view! ").size();
  const std::vector<std::size_t> sourceMode{ordinaryBrace};
  const auto oldMode = readSource(ordinary, "mode.gti", sourceMode);
  const auto newMode = readSource(ordinary, "mode.gti");
  if (!oldMode || !newMode ||
      compareSources(*oldMode, ordinary, *newMode, ordinary)) {
    std::cerr << "An unchanged body changed procedural input grammar.\n";
    return 1;
  }

  const std::string outside = "int global = view! { <p>Café ·</p> };\n"
                              "int main() { return global; }\n";
  const auto outsideBrace =
      outside.find("view! {") + std::string("view! ").size();
  const std::vector<std::size_t> outsideMode{outsideBrace};
  const auto oldOutside = readSource(outside, "outside.gti", outsideMode);
  auto changedOutside = outside;
  changedOutside.replace(changedOutside.find("Café"),
                         std::string("Café").size(), "Noël");
  const auto newOutside =
      readSource(changedOutside, "outside.gti", outsideMode);
  if (!oldOutside || !newOutside ||
      compareSources(*oldOutside, outside, *newOutside, changedOutside)) {
    std::cerr << "A source macro changed outside a function body.\n";
    return 1;
  }
  const std::string ordinaryBraceText = "int main() { return 1; }\n";
  const std::vector<std::size_t> nonMacroBrace{ordinaryBraceText.find('{')};
  const std::string twoGroups =
      "int main() { return view! { 1 } + view! { 2 }; }\n";
  const auto firstGroup = twoGroups.find("view! {") + 6;
  const auto secondGroup = twoGroups.rfind("view! {") + 6;
  const std::vector<std::size_t> unsortedGroups{secondGroup, firstGroup};
  if (readSource(ordinaryBraceText, "non_macro.gti", nonMacroBrace) ||
      readSource(ordinary, "mode.gti",
                 std::vector<std::size_t>{ordinaryBrace, ordinaryBrace}) ||
      readSource(twoGroups, "two_groups.gti", unsortedGroups)) {
    std::cerr << "A non-macro or duplicate brace was selected.\n";
    return 1;
  }

  const std::string shifted = "int first() { return 1; }\n"
                              "int second() { return view! { 3 }; }\n";
  const auto shiftedBrace =
      shifted.find("view! {") + std::string("view! ").size();
  const std::vector<std::size_t> shiftedOldGroups{shiftedBrace};
  const auto oldShifted = readSource(shifted, "shifted.gti", shiftedOldGroups);
  auto changedShifted = shifted;
  changedShifted.replace(changedShifted.find("return 1"),
                         std::string("return 1").size(), "return 10");
  const std::vector<std::size_t> shiftedNewGroups{shiftedBrace + 1};
  const auto newShifted =
      readSource(changedShifted, "shifted.gti", shiftedNewGroups);
  const auto shiftEdit =
      oldShifted && newShifted
          ? compareSources(*oldShifted, shifted, *newShifted, changedShifted)
          : std::nullopt;
  if (!shiftEdit || shiftEdit->edited.size() != 1 ||
      shiftEdit->kept.size() != 2) {
    std::cerr << "An unchanged later source group lost its relative offset.\n";
    return 1;
  }

  const std::string initializer =
      "struct Box { int value; Box() : value(view! { 3 }) {} };\n"
      "int main() { return 1; }\n";
  const auto initializerBrace =
      initializer.find("view! {") + std::string("view! ").size();
  const std::vector<std::size_t> initializerGroups{initializerBrace};
  const auto oldInitializer =
      readSource(initializer, "initializer.gti", initializerGroups);
  auto changedInitializer = initializer;
  changedInitializer.replace(changedInitializer.find("view! { 3"),
                             std::string("view! { 3").size(), "view! { 4");
  const auto newInitializer =
      readSource(changedInitializer, "initializer.gti", initializerGroups);
  const auto initializerEdit =
      oldInitializer && newInitializer
          ? compareSources(*oldInitializer, initializer, *newInitializer,
                           changedInitializer)
          : std::nullopt;
  if (!initializerEdit || !initializerEdit->initializers) {
    std::cerr << "A source macro in a constructor initializer was missed.\n";
    return 1;
  }
  return 0;
}
