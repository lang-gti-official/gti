// Whether a type holds no checked borrow is answered once per type and mode in
// an analysis context. A later question must get the answer a fresh context
// gives, and an answer that relied on the class inventory counts as such only
// for a caller that records that dependency.
#include "../../src/compiler/mir_carrier_flow.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {
using namespace lang;

const MirClassInstance *instance(const MirProgram &program,
                                 const FrontendResult &result,
                                 const std::string &name) {
  for (const auto &candidate : result.hir.classInstances())
    if (candidate.source && candidate.source->name().lexeme == name)
      return program.findClassInstance(candidate.id);
  return nullptr;
}
} // namespace

GTI_UNIT_TEST(no_borrow_answers) {
  const std::string text =
      "import std.string;\n"
      "interface Shape { int area(); };\n"
      "struct Plain {\n"
      "  int value;\n"
      "  Plain(int v) : value(v) {}\n"
      "};\n"
      "struct View {\n"
      "  std::string_view text;\n"
      "  View(std::string_view t) : text(t) {}\n"
      "};\n"
      "int measure(Shape& shape) { return shape.area(); }\n"
      "int main() {\n"
      "  Plain plain{1};\n"
      "  View view{\"text\"};\n"
      "  return plain.value - 1;\n"
      "}\n";
  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto path =
      std::filesystem::temp_directory_path() / "gti-no-borrow-answers.gti";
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
  const auto *shape = instance(program, result, "Shape");
  const auto *plain = instance(program, result, "Plain");
  const auto *view = instance(program, result, "View");
  if (!shape || !plain || !view) {
    std::cerr << "a class instance is missing\n";
    return 1;
  }
  using mir_detail::NoBorrowAnswer;
  using mir_detail::NoBorrowQuery;
  // An interface with no implementation in this program: a client may add
  // one, so only a caller recording the inventory dependency may call it
  // borrow-free.
  const std::vector<std::pair<NoBorrowQuery, NoBorrowAnswer>> expected{
      {{shape->type, true}, {true, true}},
      {{shape->type, false}, {false, false}},
      {{plain->type, false}, {true, false}},
      {{plain->type, true}, {true, false}},
      {{view->type, true}, {false, false}},
      {{view->type, false}, {false, false}},
  };
  int failures = 0;
  const auto check = [&](const std::string &what,
                         const std::vector<NoBorrowQuery> &queries) {
    const auto answers = mir_detail::noBorrowAnswers(program, queries);
    for (std::size_t i = 0; i < queries.size(); ++i) {
      const auto fresh = mir_detail::noBorrowAnswers(program, {queries[i]});
      const auto wanted = std::find_if(
          expected.begin(), expected.end(), [&](const auto &entry) {
            return entry.first.type == queries[i].type &&
                   entry.first.tracked == queries[i].tracked;
          });
      if (answers[i] != fresh.front() || answers[i] != wanted->second) {
        std::cerr << what << ": query " << i << " answered "
                  << answers[i].holdsNone << '/'
                  << answers[i].usesClassInventory << ", fresh "
                  << fresh.front().holdsNone << '/'
                  << fresh.front().usesClassInventory << ", wanted "
                  << wanted->second.holdsNone << '/'
                  << wanted->second.usesClassInventory << '\n';
        ++failures;
      }
    }
  };
  std::vector<NoBorrowQuery> forward;
  for (const auto &entry : expected)
    forward.push_back(entry.first);
  forward.insert(forward.end(), forward.begin(), forward.end());
  check("in order, twice", forward);
  check("in reverse", {forward.rbegin(), forward.rend()});
  return failures == 0 ? 0 : 1;
}
