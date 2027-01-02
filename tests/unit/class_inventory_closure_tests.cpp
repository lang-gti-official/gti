// Whether a body requires the class inventory is a closure over everything it
// calls. Deciding it for a few bodies, as an edit does, must give each of them
// the answer the whole program gives, through callers and recursion; a body
// the few do not reach is marked as requiring it.
#include "../../src/compiler/mir_storage_effects.h"
#include "../mir_proof_mark.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>

namespace {
using namespace lang;

HirFunctionInstanceId function(const FrontendResult &result,
                               const std::string &name) {
  for (const auto &f : result.hir.functionInstances())
    if (const auto *info = result.semantics.findFunction(f.declaration);
        info && info->qualifiedName == name)
      return f.id;
  return 0;
}
} // namespace

GTI_UNIT_TEST(class_inventory_closure) {
  const std::string text =
      "import std.memory;\n"
      "import std.vector;\n"
      "import std.string;\n"
      "interface Slot { int kind(); };\n"
      "struct Names<T> : public Slot {\n"
      "  mut std::vector<std::string_view> views{};\n"
      "  Names() = default;\n"
      "  int kind() override { return 1; }\n"
      "};\n"
      "struct Slots {\n"
      "  mut std::vector<std::shared_ptr<Slot>> items{};\n"
      "  Slots() = default;\n"
      "};\n"
      "void transfer(mut Slots& to, mut Slots& from) {\n"
      "  to.items.swap(from.items);\n"
      "}\n"
      "int middle() {\n"
      "  mut Slots a{}; mut Slots b{}; transfer(a, b); return 1;\n"
      "}\n"
      "int outer() { return middle() + 1; }\n"
      "int odd(int n);\n"
      "int even(int n) { return n == 0 ? middle() : odd(n - 1); "
      "}\n"
      "int odd(int n) { return n == 0 ? 0 : even(n - 1); }\n"
      "int version() { return 3; }\n"
      "int main() { return outer() + even(4) + version(); }\n";
  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto path =
      std::filesystem::temp_directory_path() / "gti-class-inventory.gti";
  const auto result = Frontend().analyze(
      path, text, {standard / "prelude.gti", path},
      {{std::filesystem::weakly_canonical(path).string(), text}}, {standard});
  if (!result.canGenerateCode()) {
    std::cerr << "the program does not compile\n";
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  // A program that the lifetime check judged gives no summaries away.
  const auto mir = gti_test::needingNoProof(result.mir);
  const auto whole = packageStorageSummaries(mir);
  const auto required = [](const MirStorageSummaries &summaries,
                           HirFunctionInstanceId id) {
    return id && id <= summaries.functions.size() &&
           summaries.functions[id - 1].requiresClassInventory;
  };
  const auto transfer = function(result, "transfer");
  const auto outer = function(result, "outer");
  const auto odd = function(result, "odd");
  const auto version = function(result, "version");
  if (!transfer || !outer || !odd || !version) {
    std::cerr << "a function has no instance\n";
    return 1;
  }
  // The case is meaningful only if the swap needs the inventory and the
  // constant does not.
  if (!required(whole, transfer) || !required(whole, outer) ||
      !required(whole, odd) || required(whole, version)) {
    std::cerr << "the whole program does not decide the expected bodies\n";
    return 1;
  }
  for (const auto &name :
       {"transfer", "middle", "outer", "even", "odd", "version", "main"}) {
    const auto id = function(result, name);
    const std::vector<MirBodyAddress> wanted{{MirBodyKind::Function, id}};
    const auto some = packageStorageSummaries(mir, &wanted);
    if (required(some, id) != required(whole, id)) {
      std::cerr << name << " is decided differently on its own\n";
      return 1;
    }
  }
  const std::vector<MirBodyAddress> only{{MirBodyKind::Function, outer}};
  if (!required(packageStorageSummaries(mir, &only), version)) {
    std::cerr << "a body nothing wanted reaches is not marked\n";
    return 1;
  }
  return 0;
}
