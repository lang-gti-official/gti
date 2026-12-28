// Check ownership constraints that can be masked by earlier diagnostics.
// Change only a copy of the inspected MIR, never what the compiler executes.
#include "../../src/compiler/regions/body.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>

namespace {
using namespace lang;

template <class Test> int inspect(std::string source, Test test) {
  bool observed = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    observed = test(schemes, hir, mir);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "witness.gti", std::move(source),
      {root / "prelude.gti"}, {}, {root});
  if (observed && result.canGenerateCode())
    return 0;
  std::cerr << "failed to reproduce the required checked MIR rule\n";
  for (const auto &diagnostic : result.diagnostics)
    std::cerr << diagnostic.code << ' ' << diagnostic.message << '\n';
  return 1;
}

bool verdict(const RegionCheckReport &report, std::string_view name,
             RegionVerdict expected, std::string_view reason = {}) {
  const RegionBodyReport *matched = nullptr;
  for (const auto &row : report.bodies) {
    if (row.name != name)
      continue;
    if (matched)
      return false;
    matched = &row;
  }
  if (matched && !matched->verification && matched->verdict == expected &&
      (reason.empty() || matched->unsupported.contains(std::string(reason))))
    return true;
  std::cerr << formatRegionReport(report, true);
  return false;
}

// The ordinary object holds its mutable reference directly. Give the
// otherwise identical MIR an alternative layout to exercise the projection
// that today's source language cannot declare on a consuming receiver.
GTI_UNIT_TEST(region_check_alternative_lending) {
  return inspect(R"(
struct Box { mut int n; Box(int v): n(v) {} };
struct Holder<lifetime o> {
  mut Box&<o> direct;
  Holder(mut Box&<o> b) : direct(b) {}
  int&<o> take() && { return this.direct.n; }
};
int main(){ mut Box x{3}; int& r = Holder<_>(x).take(); return r; }
)",
                 [](RegionSchemeProvider &schemes, const HirProgram &hir,
                    const MirProgram &mir) {
                   if (!verdict(checkRegions(hir, mir, schemes), "Holder::take",
                                RegionVerdict::Accepted))
                     return false;
                   auto other = mir;
                   for (const auto &item : hir.classInstances()) {
                     if (!item.source || item.source->name().lexeme != "Holder")
                       continue;
                     auto *instance = const_cast<MirClassInstance *>(
                         other.findClassInstance(item.id));
                     if (!instance || instance->unionLayout)
                       return false;
                     instance->unionLayout.emplace();
                     return verdict(checkRegions(hir, other, schemes),
                                    "Holder::take", RegionVerdict::Rejected);
                   }
                   return false;
                 });
}

// A missing end is not evidence that a destructor cannot use the mutable
// reference. Keep the caller, its argument and all its other uses identical.
GTI_UNIT_TEST(region_check_consumed_without_end) {
  return inspect(
      R"(
struct Box { mut int n; Box(int v): n(v) {} };
struct Guard<lifetime o> {
  mut Box&<o> direct;
  Guard(mut Box&<o> b) : direct(b) {}
  ~Guard() { this.direct.n=4; }
  int take() && { return this.direct.n; }
};
int main() { mut Box x{3}; return Guard<_>(x).take(); }
)",
      [](RegionSchemeProvider &schemes, const HirProgram &hir,
         const MirProgram &mir) {
        if (!verdict(checkRegions(hir, mir, schemes), "main",
                     RegionVerdict::Accepted))
          return false;
        auto other = mir;
        for (const auto &item : hir.functionInstances()) {
          if (!item.source || item.source->name().lexeme != "main")
            continue;
          auto &fn = const_cast<MirFunctionInstance &>(
              *other.findFunctionInstance(item.id));
          std::size_t drops = 0;
          for (auto &block : fn.body.blocks)
            for (auto &inst : block.instructions)
              if (inst.kind == MirInstructionKind::Drop && !inst.tombstone) {
                inst.tombstone = true;
                ++drops;
              }
          return drops && verdict(checkRegions(hir, other, schemes), "main",
                                  RegionVerdict::Unsupported,
                                  "a consumed object whose end is not known");
        }
        return false;
      });
}

// Overwriting a borrowed object invalidates the borrow. Only a path that
// follows a mutable reference can start naming another object after a store.
// Inspect the retirement relation itself, before a conflict masks mistakes.
GTI_UNIT_TEST(region_check_direct_borrow_retirement) {
  return inspect(
      R"(
struct Kept<lifetime a> {
  int&<a> item;
  Kept(int&<a> x) : item(x) {}
};
int read(Kept<_>& held){ return held.item; }
int main() { int x=1; int y=2; mut Kept value{x}; int saved=read(value); value=Kept<_>(y); return saved; }
)",
      [](RegionSchemeProvider &schemes, const HirProgram &hir,
         const MirProgram &mir) {
        regions::TypeTable types(hir, mir, schemes);
        for (const auto &fn : hir.functionInstances()) {
          if (!fn.source || fn.source->name().lexeme != "main")
            continue;
          const auto writes = regions::findWrites(
              fn.body, {SchemeOwner::Kind::Function, fn.declaration}, hir,
              schemes);
          const auto result = regions::generateBody(
              hir, mir, types, {MirBodyKind::Function, fn.id}, {}, {}, &fn.body,
              writes);
          const auto &problem = result.problem;
          const bool direct =
              std::ranges::any_of(problem.loans, [](const auto &loan) {
                return loan.local && loan.place.projections.empty();
              });
          const bool overwrites =
              std::ranges::any_of(problem.variables, [](const auto &var) {
                return var.definitions.size() >= 2;
              });
          if (result.unsupported.empty() && direct && overwrites &&
              problem.retired.empty())
            return true;
          std::cerr << "unsupported " << result.unsupported.size() << " direct "
                    << direct << " overwrites " << overwrites << " retired "
                    << problem.retired.size() << '\n';
        }
        return false;
      });
}

// A reference stored through a capture needs the enclosing closure even if
// its local binding number also exists in the surrounding function.
GTI_UNIT_TEST(region_check_missing_capture_context) {
  return inspect(R"(
int main() { int value=1; int& held=value; return held; }
)",
                 [](RegionSchemeProvider &schemes, const HirProgram &hir,
                    const MirProgram &mir) {
                   if (!verdict(checkRegions(hir, mir, schemes), "main",
                                RegionVerdict::Accepted))
                     return false;
                   auto other = mir;
                   for (const auto &fn : hir.functionInstances()) {
                     if (!fn.source || fn.source->name().lexeme != "main")
                       continue;
                     auto &body = const_cast<MirFunctionInstance &>(
                                      *other.findFunctionInstance(fn.id))
                                      .body;
                     std::size_t changed = 0;
                     for (auto &place : body.places)
                       if (place.root == MirPlaceRootKind::Binding &&
                           place.projections.empty() &&
                           place.type.kind == SemanticType::Reference) {
                         place.capture = 1;
                         ++changed;
                       }
                     if (!changed)
                       std::cerr << "no stored reference\n";
                     return changed &&
                            verdict(
                                checkRegions(hir, other, schemes), "main",
                                RegionVerdict::Unsupported,
                                "a captured variable apart from its closure");
                   }
                   return false;
                 });
}
} // namespace
