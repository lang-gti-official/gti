// Shadow decisions and replay must agree with fresh verified application facts.
#include "gti/frontend_shadow.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(frontend_shadow) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang::frontend_shadow;
  for (auto profile : {Profile::Build, Profile::Editor}) {
    const auto run = [&](std::string expr, std::string extra = "",
                         std::string calls = "leaf(leaf(n))") {
      return analyze(profile, "shadow.gti",
                     "int leaf(int n) { return " + expr +
                         "; } int twice(int n) { return " + calls +
                         "; } "
                         "int main() { return twice(4); }" +
                         extra);
    };
    const auto base = run("1");
    const auto edit = run("22");
    const auto effect = run("12 / n");
    const auto interface = run("1", " int other() { return 7; }");
    if (!base || !edit || !effect || !interface) {
      std::cerr << "Missing revision " << bool(base) << bool(edit)
                << bool(effect) << bool(interface) << '\n';
      return 1;
    }
    auto check = [&](const Revision *prior, const Revision &fresh,
                     Decision leaf, Decision twice, Decision main) {
      auto report = compare(prior, fresh);
      for (const auto &[name, decision] : report.decisions)
        std::cerr << name << " " << int(decision) << " ";
      std::cerr << "mismatches " << report.mismatches.size() << '\n';
      return report.mismatches.empty() && report.decisions.at("leaf") == leaf &&
             report.decisions.at("twice") == twice &&
             report.decisions.at("main") == main &&
             (twice != Decision::Hit ||
              report.replayed.at("twice") ==
                  std::vector<std::string>{"leaf", "leaf"});
    };
    using enum Decision;
    if (!check(nullptr, *base, Cold, Cold, Cold) ||
        !check(&*base, *base, Hit, Hit, Hit) ||
        !check(&*base, *edit, Body, Hit, Hit) ||
        !check(&*base, *effect, Body, Dependency, Dependency) ||
        !check(&*base, *interface, Interface, Interface, Interface))
      return 1;
    const auto sum = run("1", "", "leaf(n) + leaf(n)");
    const auto sumEffect = run("12 / n", "", "leaf(n) + leaf(n)");
    const auto noCalls = run("1", "", "n");
    if (!sum || !sumEffect || !noCalls ||
        !check(&*sum, *sumEffect, Body, Dependency, Hit) ||
        !check(&*base, *noCalls, Hit, Body, Hit))
      return 1;
    auto damaged = *base;
    damaged.functions.at("twice").demands.pop_back();
    if (!compare(&damaged, *base).mismatches.contains("twice"))
      return 1;
    damaged = *base;
    damaged.functions.at("leaf").summary.facts += "extra";
    if (!compare(&damaged, *base).mismatches.contains("leaf"))
      return 1;
    damaged = *base;
    damaged.functions.at("leaf").identity.clear();
    if (!check(&damaged, *base, Cold, Cold, Cold))
      return 1;
    damaged = *base;
    damaged.profile =
        profile == Profile::Build ? Profile::Editor : Profile::Build;
    if (!check(&damaged, *base, Interface, Interface, Interface))
      return 1;
    auto cycle = run("leaf(n)");
    if (!cycle || !check(&*base, *cycle, Cycle, Cycle, Cycle) ||
        !check(&*cycle, *cycle, Cycle, Cycle, Cycle))
      return 1;
    // Every ordered transition includes undo and a different repair.
    std::vector<Revision> revisions;
    for (auto expr : {"1", "42", "n", "12 / n"})
      for (auto calls :
           {"n", "leaf(n)", "leaf(leaf(n))", "leaf(n) + leaf(n)"}) {
        auto revision = run(expr, "", calls);
        if (!revision)
          return 1;
        revisions.push_back(std::move(*revision));
      }
    for (const auto &before : revisions)
      for (const auto &after : revisions) {
        const auto report = compare(&before, after);
        if (!report.mismatches.empty() || report.decisions.size() != 3)
          return 1;
        for (const auto &[name, decision] : report.decisions)
          if (decision != Body && decision != Dependency && decision != Hit)
            return 1;
      }
    if (run("unknown") || run("1", " constexpr int k = 1;") ||
        run("1", " int leaf() { return 2; }"))
      return 1;
  }
  return 0;
}
