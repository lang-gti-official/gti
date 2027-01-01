// Edit detection reuses the source grammar selected by the actual loader.
#include "../../src/driver/source_changes.h"
#include "unit_test.h"

#include <algorithm>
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
  if (!initializerEdit || initializerEdit->initializers.size() != 1) {
    std::cerr << "A source macro in a constructor initializer was missed.\n";
    return 1;
  }
  return 0;
}

GTI_UNIT_TEST(source_changes_space_in_bodies) {
  using namespace lang::driver::detail;
  const auto compare = [](const std::string &before, const std::string &after,
                          std::vector<std::size_t> oldGroups = {},
                          std::vector<std::size_t> newGroups = {}) {
    const auto then = readSource(before, "space.gti", oldGroups);
    const auto now = readSource(after, "space.gti", newGroups);
    return then && now ? compareSources(*then, before, *now, after)
                       : std::nullopt;
  };
  const std::string before = "int one(int a) { return a + 1; }\n"
                             "int two() { return one(2); }\n";
  const std::string after =
      "int one(int a) { // Adds.\n  return a /* it */ + 1;"
      " }\nint two() { return one(2); }\n";
  const auto spaced = compare(before, after);
  if (!spaced || !spaced->edited.empty() || spaced->respaced.size() != 1 ||
      !spaced->respaced.contains(before.find("one"))) {
    std::cerr << "A comment in a body was an edit of its code.\n";
    return 1;
  }
  // Each token is found where it now is.
  for (const auto *token : {"return a", "+ 1", "two", "one(2)"}) {
    const auto was = before.find(token), now = after.find(token);
    const auto part = std::ranges::find_if(spaced->moved, [&](const auto &row) {
      return row.start <= was && was < row.end;
    });
    if (part == spaced->moved.end() ||
        was + static_cast<std::size_t>(part->bytes) != now ||
        lineAt(before, was) + part->lines != lineAt(after, now)) {
      std::cerr << "'" << token << "' was not found where it moved.\n";
      return 1;
    }
  }
  const auto changed = compare(before, "int one(int a) { return a +  2; }\n"
                                       "int two() { return one(2); }\n");
  if (!changed || changed->edited.size() != 1 || !changed->respaced.empty()) {
    std::cerr << "Changed code was only other space.\n";
    return 1;
  }
  // A macro can read the space in its argument.
  const std::string macro = "int main() { return text! { a b }; }\n";
  const std::string wide = "int main() { return text! { a  b }; }\n";
  const std::vector<std::size_t> group{macro.find("{ a")};
  const auto argument = compare(macro, wide, group, group);
  if (!argument || argument->edited.size() != 1 ||
      !argument->respaced.empty()) {
    std::cerr << "Other space in a macro's argument was not an edit.\n";
    return 1;
  }
  return 0;
}
