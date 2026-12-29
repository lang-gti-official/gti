// Check ownership constraints that can be masked by earlier diagnostics.
// Change only a copy of the inspected MIR, never what the compiler executes.
#include "../../src/compiler/regions/body.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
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
GTI_UNIT_TEST_OWN_CHECK(region_check_alternative_lending) {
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
GTI_UNIT_TEST_OWN_CHECK(region_check_consumed_without_end) {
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
GTI_UNIT_TEST_OWN_CHECK(region_check_direct_borrow_retirement) {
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
        regions::TypeTable types(mir, schemes);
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
GTI_UNIT_TEST_OWN_CHECK(region_check_missing_capture_context) {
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

// A mutable argument reserves its place before later inputs are evaluated.
// Check both accesses directly: the final verdict can be identical if no
// competing loan happens to be live at the reservation.
GTI_UNIT_TEST_OWN_CHECK(region_check_argument_reservation_access) {
  return inspect(
      R"(
void add(mut int& dst, int n) { dst += n; }
int main() { mut int x = 1; add(x, 2); return x; }
)",
      [](RegionSchemeProvider &schemes, const HirProgram &hir,
         const MirProgram &mir) {
        using namespace regions;
        TypeTable types(mir, schemes);
        for (const auto &fn : hir.functionInstances()) {
          if (!fn.source || fn.source->name().lexeme != "main")
            continue;
          const auto writes =
              findWrites(fn.body, {SchemeOwner::Kind::Function, fn.declaration},
                         hir, schemes);
          const auto generated =
              generateBody(hir, mir, types, {MirBodyKind::Function, fn.id}, {},
                           {}, &fn.body, writes);
          const auto &problem = generated.problem;
          if (!generated.unsupported.empty())
            return false;
          for (const auto &activation : problem.accesses) {
            if (!activation.through ||
                *activation.through >= problem.loans.size())
              continue;
            const auto &reserved = problem.loans[*activation.through];
            if (reserved.exclusive ||
                activation.kind != AccessKind::Exclusive ||
                reserved.place != activation.place ||
                reserved.issued >= activation.at)
              return false;
            return std::ranges::any_of(
                problem.accesses, [&](const auto &access) {
                  return access.at == reserved.issued &&
                         access.place == reserved.place &&
                         access.kind == AccessKind::Read;
                });
          }
        }
        return false;
      });
}

// A real conflicting write keeps its exact future-use location when its own
// lowered block has no source association. Only copied diagnostic links change.
GTI_UNIT_TEST_OWN_CHECK(region_check_cross_block_conflict_location) {
  const std::string source = "int tested(bool change) {\n"
                             "  mut int value = 1;\n"
                             "  int& held = value;\n"
                             "  if (change) {\n"
                             "    value = 2;\n"
                             "  }\n"
                             "  return held;\n"
                             "}\n"
                             "int main() { return tested(true); }\n";
  unsigned observed = 0;
  int failures = 0;
  FrontendOptions options;
  // This is an intentional borrow conflict. Do not overlook parser, MIR or
  // unrelated semantic diagnostics just to reach the new checker.
  options.overlook = [](const Diagnostic &d) {
    return d.code == "GTI-S2127" || d.code == "GTI-S2017";
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    ++observed;
    const auto conflict = [&](const MirProgram &program) {
      const auto report = checkRegions(hir, program, schemes);
      std::optional<RegionCheckError> found;
      for (const auto &body : report.bodies) {
        if (body.name != "tested")
          continue;
        if (found || body.verdict != RegionVerdict::Rejected ||
            body.verification || !body.unsupported.empty() ||
            body.errors.size() != 1)
          throw std::runtime_error("expected one checked write conflict");
        found = body.errors.front();
      }
      if (!found || found->kind != "written-while-borrowed" ||
          !found->instruction || !found->source || !found->borrow ||
          found->borrow->line != 3)
        throw std::runtime_error("missing write or borrow location");
      return *found;
    };
    const auto error = conflict(mir);
    if (error.source->line != 5)
      throw std::runtime_error("missing original write location");
    MirProgram copy = mir;
    MirBlock *conflictBlock = nullptr;
    for (const auto &fn : hir.functionInstances()) {
      if (!fn.source || fn.source->name().lexeme != "tested")
        continue;
      const auto *body = findMirBody(copy, {MirBodyKind::Function, fn.id});
      if (!body)
        throw std::runtime_error("missing tested MIR body");
      for (auto &block : const_cast<MirBody &>(*body).blocks)
        for (const auto &op : block.instructions)
          if (op.id == error.instruction)
            conflictBlock = &block;
    }
    if (!conflictBlock)
      throw std::runtime_error("missing conflicting write");
    for (auto &op : conflictBlock->instructions) {
      op.hirValue = 0;
      op.hirStatement = 0;
    }
    // The nearest written operation is the successor's use of held, not
    // the original borrow or a location anywhere on the return statement.
    const auto use = source.find("held;", source.find("return held;"));
    const SourceSpan expected{error.source->source, use, use + 4, 7};
    const auto actual = conflict(copy);
    if (actual.instruction != error.instruction ||
        actual.message != error.message || actual.borrow != error.borrow ||
        actual.source != expected)
      ++failures;
    if (conflict(mir).source != error.source)
      ++failures;
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  (void)Frontend(options).analyze(std::filesystem::current_path() /
                                      "cross_block_location.gti",
                                  source, {root / "prelude.gti"}, {}, {root});
  return failures + (observed != 1);
}
