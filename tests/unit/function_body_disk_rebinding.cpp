// A fresh parser rebinds saved HIR call sites after an earlier source edit.
#include "gti/compiled_template_body.h"
#include "gti/driver/artifact.h"
#include "gti/driver/process.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "gti/parser.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>

namespace {
constexpr std::string_view original =
    "int helper(int x) { return x + 1; }\n"
    "int compute(int x) { mut int value = helper(x); "
    "if (value > 4) { value += helper(value); } return value; }\n"
    "int main() { return compute(4); }\n";
constexpr int cacheMiss = 3;
int produce(const std::filesystem::path &path) {
  auto accepted = lang::Frontend().analyze("input.gti", std::string(original));
  if (!accepted.canGenerateCode())
    return 1;
  std::ofstream out(path, std::ios::binary);
  for (const auto &function : accepted.hir.functionInstances()) {
    if (!function.source || function.source->name().lexeme != "compute")
      continue;
    auto body = lang::indexCompiledBodySources(*function.source->body());
    if (!body)
      return 1;
    out << std::quoted(body->identity) << '\n';
    std::size_t calls = 0;
    for (const auto &value : function.body.values) {
      if (!value.source || !lang::exprAs<lang::Call>(value.source))
        continue;
      auto found = std::find(body->expressions.begin(), body->expressions.end(),
                             value.source);
      if (found == body->expressions.end() || !value.functionTarget)
        return 1;
      const auto &origin = value.source->writtenOrigin();
      if (!origin)
        return 1;
      out << (found - body->expressions.begin()) << ' '
          << std::quoted(std::string(
                 original.substr(origin->start, origin->end - origin->start)))
          << '\n';
      ++calls;
    }
    out << "done\n";
    out.close();
    return calls == 2 && out ? 0 : 1;
  }
  return 1;
}
int consume(const std::filesystem::path &path, bool editBody) {
  std::string source =
      "// Unrelated edit moved all declarations.\n\n" + std::string(original);
  if (editBody)
    source[source.find('>')] = '<';
  lang::Lexer lexer;
  lang::Parser parser(lexer.scan(source, "input.gti"), source);
  auto program = parser.parse();
  if (lexer.hadError() || parser.hadError())
    return 1;
  std::ifstream in(path, std::ios::binary);
  std::string identity;
  if (!(in >> std::quoted(identity)))
    return 1;
  for (const auto &stmt : program.declarations()) {
    auto *function = lang::stmtAs<lang::FunctionDecl>(stmt.get());
    if (!function || function->name().lexeme != "compute")
      continue;
    auto body = lang::indexCompiledBodySources(*function->body());
    if (!body || body->identity != identity)
      return cacheMiss;
    for (int n = 0; n < 2; ++n) {
      std::size_t ordinal;
      std::string spelling;
      if (!(in >> ordinal >> std::quoted(spelling)) ||
          ordinal >= body->expressions.size())
        return 1;
      const auto *expr = body->expressions[ordinal];
      const auto &origin = expr->writtenOrigin();
      if (!lang::exprAs<lang::Call>(expr) || !origin ||
          source.substr(origin->start, origin->end - origin->start) != spelling)
        return 1;
    }
    std::string end;
    return (in >> end) && end == "done" && !(in >> end) ? 0 : 1;
  }
  return 1;
}
} // namespace
GTI_UNIT_TEST(function_body_disk_rebinding) {
  if (argc == 3) {
    const std::string_view mode = argv[1];
    if (mode == "write")
      return produce(argv[2]);
    if (mode == "read" || mode == "edited")
      return consume(argv[2], mode == "edited");
    return 1;
  }
  const auto path = lang::driver::stagedArtifactPath(
      std::filesystem::temp_directory_path() / "gti-body-rebinding");
  lang::driver::TemporaryArtifact cleanup(path, true);
  for (const auto *mode : {"write", "read", "edited"}) {
    auto result = lang::driver::invokeProcess({argv[0], mode, path.string()});
    if (result.driverDiagnostic || result.signal || result.timedOut ||
        result.exitCode !=
            (std::string_view(mode) == "edited" ? cacheMiss : 0)) {
      std::cerr << mode << " exited " << result.exitCode << ": "
                << result.output << '\n';
      return 1;
    }
  }
  return 0;
}
