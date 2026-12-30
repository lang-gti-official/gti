// Global storage classification comes from declarations, not access modes in
// one body.
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <map>

GTI_UNIT_TEST(region_storage_declaration_facts) {
  using namespace lang;
  std::map<SymbolId, std::optional<RegionStorageDeclaration>> facts;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    for (const auto &step : mir.programInitializationPlan().steps)
      facts.emplace(step.symbol, schemes.storageDeclaration(step.symbol));
    for (const auto &slot : mir.threadLocalStorage())
      facts.emplace(slot.symbol, schemes.storageDeclaration(slot.symbol));
    for (const auto &address : enumerateMirBodyAddresses(mir))
      if (const auto *body = findMirBody(mir, address))
        for (const auto &place : body->places)
          if (place.symbol)
            facts.emplace(place.symbol,
                          schemes.storageDeclaration(place.symbol));
  };
  const auto result = Frontend(options).analyze("storage-facts.gti", R"(
mut int changing = 1;
int fixed = 2;
thread_local int per_thread = 3;
int main() {
  int local = 4;
  return changing + fixed + per_thread + local;
}
)");
  if (!gti_test::accepted(result) || !result.mirValid)
    return 1;
  bool changing = false, fixed = false, thread = false;
  for (const auto &symbol : result.semantics.database().symbols()) {
    if (symbol.name != "changing" && symbol.name != "fixed" &&
        symbol.name != "per_thread")
      continue;
    const auto found = facts.find(symbol.id);
    if (found == facts.end() || !found->second ||
        found->second->identity.empty() || found->second->foreignStorage)
      return 2;
    const auto &fact = *found->second;
    if (symbol.name == "changing")
      changing = fact.mutableStorage && !fact.threadLocal;
    if (symbol.name == "fixed")
      fixed = !fact.mutableStorage && !fact.threadLocal;
    if (symbol.name == "per_thread")
      thread = !fact.mutableStorage && fact.threadLocal;
  }
  return changing && fixed && thread ? 0 : 3;
}
