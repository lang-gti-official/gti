#include "gti/formatter.h"
#include "gti/lexer.h"
#include "gti/module_name.h"
#include "unit_test.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

// `async` is a keyword except as a later path segment: after an
// `IDENTIFIER ::` pair, as a later component of an import path, and in a
// `module` header. The lexer decides, so every token consumer agrees.
namespace {
void expect(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

// The kinds of every `async`/`await` spelling in `source`, in order.
std::vector<lang::TokenKind> wordKinds(const std::string &source) {
  lang::Lexer lexer;
  std::vector<lang::TokenKind> kinds;
  for (const lang::Token &token : lexer.scan(source, "path.gti"))
    if (token.lexeme == "async" || token.lexeme == "await")
      kinds.push_back(token.kind);
  expect(!lexer.hadError(), "path-segment probe should lex: " + source);
  return kinds;
}

void expectKinds(const std::string &source,
                 std::vector<lang::TokenKind> expected) {
  expect(wordKinds(source) == expected,
         "unexpected async classification in: " + source);
}

void testLexicalClassification() {
  using lang::TokenKind;
  constexpr TokenKind name = TokenKind::IDENTIFIER;
  constexpr TokenKind keyword = TokenKind::ASYNC;
  expectKinds("import std.async;", {name});
  expectKinds("export import lib.async.io;", {name});
  expectKinds("import async;", {keyword});
  expectKinds("import async.io;", {keyword});
  expectKinds("export module async;", {name});
  expectKinds("module lib.async;", {name});
  expectKinds("namespace lib::async::async {}", {name, name});
  expectKinds("int f() { return lib:: /* gap */ async::run(); }", {name});
  expectKinds("async lib::async::reply f();", {keyword, name});
  // A first segment, a leading `::`, a generic qualifier and member access
  // keep the keyword.
  expectKinds("namespace async {}", {keyword});
  expectKinds("int f() { return ::async::x; }", {keyword});
  expectKinds("box<int>::async value;", {keyword});
  expectKinds("int f(S s) { return s.async; }", {keyword});
  expectKinds("int f() { return a.async; }", {keyword});
  // `await` is never a name.
  expectKinds("namespace lib::await {}", {TokenKind::AWAIT});
  expectKinds("import std.await;", {TokenKind::AWAIT});
}

void testModuleNames() {
  expect(lang::isModuleName("async") && lang::isModuleName("lib.async") &&
             lang::isModuleName("async.io"),
         "an owner-local module name may use async in any component");
  expect(!lang::isModuleName("lib.await") && !lang::isModuleName("await"),
         "await never names a module");
  expect(!lang::isModuleNameComponent("async"),
         "an import alias cannot be async");
}

void testFormatting() {
  const lang::Formatter formatter;
  const std::string source = "import std.async;\nnamespace lib::async {\n"
                             "int x() { return std::async::run(f()); }\n}\n";
  const std::string formatted = formatter.format(source);
  expect(formatted.find("std::async::run(f())") != std::string::npos &&
             formatted.find("namespace lib::async {") != std::string::npos &&
             formatter.format(formatted) == formatted,
         "formatting keeps path-segment async tight and stable");
}
} // namespace

GTI_UNIT_TEST(path_segment_keyword) {
  testLexicalClassification();
  testModuleNames();
  testFormatting();
  std::cout << "Path-segment keyword tests passed\n";
  return 0;
}
