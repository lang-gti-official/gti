// With debug information, HIR and what follows read where the source of a
// value was written. In a generic instance the source can be an expression
// that a procedural macro made for this instance only. The program must keep
// it, because the instance's analysis is gone by then (#1548).
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace {

const char *const kLibrary = R"gti(export module library;
import std.syntax;
export #macro(proc) std::syntax::expr same(std::syntax::tokens input) {
  return std::syntax::parse(
      std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64));
}
)gti";
const char *const kMain = R"gti(import "library.gti";
T relay<T>(T value) { return same!({value}); }
struct Box<T> {
  T value;
  Box(T given) : value(given) { T made = same!({given}); }
  ~Box() { T last = same!({this.value}); }
  T get() { return same!({this.value}); }
};
int main() {
  Box<int> box{relay<int>(0)};
  return box.get();
}
)gti";

} // namespace

GTI_UNIT_TEST(debug_info_macro_instances) {
  using namespace lang;
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto directory =
      std::filesystem::canonical(std::filesystem::temp_directory_path());
  const std::unordered_map<std::string, std::string> overrides{
      {(directory / "library.gti").string(), kLibrary}};
  FrontendOptions options;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  const auto result = Frontend(options).analyze(
      directory / "main.gti", std::string(kMain), {root / "stdlib/prelude.gti"},
      overrides, {root / "stdlib"});
  if (!result.canGenerateCode()) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return 1;
  }
  std::unordered_set<const void *> kept;
  for (const auto &owner : result.hir.sourceStatementOwners())
    kept.insert(owner.get());
  // The expansion itself is a value's source. Compare addresses only: a
  // source that is not kept is already destroyed.
  const auto keeps = [&](const HirBody &body, const char *what) {
    for (const auto &value : body.values)
      if (kept.contains(value.source))
        return true;
    std::cerr << "The expansion in " << what << " is not kept.\n";
    return false;
  };
  bool complete = true;
  std::size_t functions = 0;
  for (const auto &instance : result.hir.functionInstances()) {
    const auto *function = result.semantics.findFunction(instance.declaration);
    if (!function || (!function->qualifiedName.ends_with("relay") &&
                      !function->qualifiedName.ends_with("get")))
      continue;
    ++functions;
    complete =
        keeps(instance.body, function->qualifiedName.c_str()) && complete;
  }
  for (const auto &instance : result.hir.constructorInstances())
    complete = keeps(instance.body, "the constructor") && complete;
  for (const auto &instance : result.hir.destructorInstances())
    complete = keeps(instance.body, "the destructor") && complete;
  if (functions != 2 || result.hir.constructorInstances().size() != 1 ||
      result.hir.destructorInstances().size() != 1) {
    std::cerr << "Expected one instance of each body.\n";
    return 1;
  }
  return complete ? 0 : 1;
}
