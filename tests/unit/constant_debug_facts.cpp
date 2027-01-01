// A constant is evaluated without debug facts. What it uses first and the
// program uses again keeps the facts it has without the constant.
#include "gti/frontend.h"
#include "unit_test.h"

#include <iostream>
#include <set>
#include <string>

namespace {

// The functions of the program with their named variables and where every
// statement stands; empty when the program does not compile.
std::set<std::string> debugFacts(const std::string &constant) {
  using namespace lang;
  auto frontend =
      Frontend({.sourceDebugProfile = SourceDebugProfile::LexicalV1})
          .analyze("constant-debug-facts.gti", R"(
struct Slot<T> {
  const T* place = nullptr;
  constexpr Slot(const T* from) : place(from) {}
  constexpr const T* where() {
    const T* held = this.place;
    return held;
  }
};
constexpr const T* inner<T>(const T* from) {
  const T* deep = from;
  return deep;
}
constexpr const T* outer<T>(const T* from) {
  const T* one = inner<T>(from);
  Slot<T> slot{one};
  const T* two = slot.where();
  return two;
}
constexpr int[4] table = {4, 5, 6, 7};
constexpr const int* first = )" + constant +
                                                   R"(;
int main() {
  const int* here = outer<int>(&table[1]);
  const int* there = inner<int>(&table[2]);
  Slot<int> own{here};
  unsafe { return *here + *there + *own.where() + *first - 23; }
}
)");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return {};
  }
  std::set<std::string> facts;
  for (const auto &instance : frontend.mir.functionInstances()) {
    const auto *function =
        frontend.semantics.findFunction(instance.declaration);
    const auto &tables = instance.body.sourceDebug.tables;
    if (!function || !tables)
      continue;
    const std::string &name = function->qualifiedName;
    for (const auto &local : tables->locals)
      facts.insert(name + "." + local.declaration.name + ":" +
                   std::to_string(local.declaration.declaration.line));
    for (const auto &statement : tables->statements)
      facts.insert(name + ":" + std::to_string(statement.source.line));
  }
  return facts;
}

} // namespace

GTI_UNIT_TEST(constant_debug_facts_of_reused_instances) {
  const auto plain = debugFacts("&table[3]");
  const auto evaluated = debugFacts("outer<int>(&table[3])");
  bool failed = false;
  for (const char *fact :
       {"outer.slot:16", "inner.deep:11", "Slot::where.held:6"})
    if (!plain.contains(fact)) {
      std::cerr << "the program without the constant lacks " << fact << '\n';
      failed = true;
    }
  if (plain != evaluated) {
    failed = true;
    for (const auto &fact : plain)
      if (!evaluated.contains(fact))
        std::cerr << "the constant took away " << fact << '\n';
    for (const auto &fact : evaluated)
      if (!plain.contains(fact))
        std::cerr << "the constant added " << fact << '\n';
  }
  if (failed)
    for (const auto &fact : plain)
      std::cerr << "  " << fact << '\n';
  return failed ? 1 : 0;
}
