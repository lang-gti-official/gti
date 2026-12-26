// Late function binders keep their positions alongside already known lifetimes.
#include "gti/lexer.h"
#include "gti/parser.h"
#include "unit_test.h"

#include <iostream>
#include <string_view>
#include <utility>
#include <vector>

GTI_UNIT_TEST(result_lifetime_order) {
  using namespace lang;
  for (bool generated : {false, true}) {
    Lexer lexer;
    auto tokens = lexer.scan(R"(
struct Box<lifetime outer> {
  Nested<Group<a, static, b, outer, _, this, a, int>> project<lifetime a, lifetime b>();
};
)",
                             "order.gti");
    if (generated) {
      // Tokens from a single expansion can share the same diagnostic span.
      for (auto &token : tokens) {
        token.generated = true;
        token.position = 0;
      }
    }
    Parser parser(std::move(tokens));
    const auto program = parser.parse();
    if (lexer.hadError() || !parser.errors().empty() ||
        program.declarations().size() != 1)
      return 1;
    const auto *box = stmtAs<ClassDecl>(program.declarations()[0].get());
    if (!box || box->members().size() != 1)
      return 2;
    const auto *method = stmtAs<FunctionDecl>(box->members()[0].get());
    if (!method || method->returnType().arguments.size() != 1)
      return 3;
    const auto &group = method->returnType().arguments.front();
    std::vector<std::string_view> names;
    for (const auto &argument : group.lifetimeArguments)
      names.push_back(argument.name.last().lexeme);
    if (names != std::vector<std::string_view>{"a", "static", "b", "outer", "_",
                                               "this", "a"} ||
        group.arguments.size() != 1 ||
        group.arguments.front().name.last().lexeme != "int") {
      std::cerr << "unexpected result arguments (generated=" << generated
                << "):";
      for (auto name : names)
        std::cerr << ' ' << name;
      std::cerr << '\n';
      return 4;
    }
  }
  return 0;
}
