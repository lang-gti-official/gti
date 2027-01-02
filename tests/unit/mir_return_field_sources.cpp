// A return's named stored region does not implicitly borrow its container.
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

GTI_UNIT_TEST(mir_return_field_sources) {
  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  int failures = 0;
  const auto require = [&](bool ok, const char *message) {
    if (!ok) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  struct Case {
    const char *outer;
    const char *constraint;
    bool whole;
  };
  for (const auto test :
       {Case{"c", "", false}, Case{"a", "", true},
        Case{"c", "requires outlives<c,a>", true},
        Case{"c", "requires outlives<a,c>", false}, Case{"", "", false}}) {
    for (bool mutableField : {false, true}) {
      for (bool alias : {false, true}) {
        std::string source = R"gti(
struct View<lifetime a> { int&<a> value; View(int&<a> v) : value(v) {} };
struct Pair<lifetime a, lifetime b> { MUTint&<a> first; int&<b> second;
  Pair(MUTint&<a> x, int&<b> y) : first(x), second(y) {} };
View<a> pick<lifetime a, lifetime b, lifetime c>(Pair<a,b>&OUTER pair) CONSTRAINT {
  return View<_>(pair.first);
}
int main() { mut int x=3; int y=4; Pair<_,_> pair{x,y}; VIEW return view.value-3; }
)gti";
        const auto replace = [&](const std::string &from,
                                 const std::string &to) {
          for (std::size_t at = 0;
               (at = source.find(from, at)) != std::string::npos;
               at += to.size())
            source.replace(at, from.size(), to);
        };
        replace("MUT", mutableField ? "mut " : "");
        replace("OUTER", std::string(test.outer).empty()
                             ? ""
                             : "<" + std::string(test.outer) + ">");
        replace("CONSTRAINT", test.constraint);
        replace("VIEW", alias ? "auto& ref=pair; auto view=pick(ref);"
                              : "auto view=pick(pair);");
        const auto result =
            Frontend().analyze("return-field.gti", source,
                               {library / "prelude.gti"}, {}, {library});
        // A mutable reference that is read through a shared one lives no longer
        // than the shared one, as in Rust.
        if (mutableField && !test.whole) {
          require(!result.canGenerateCode() &&
                      std::ranges::any_of(
                          result.diagnostics,
                          [](const auto &d) { return d.code == "GTI-S2127"; }),
                  "mutable field outlived the shared object it came through");
          continue;
        }
        require(result.canGenerateCode() &&
                    lang::verifyMirProgram(result.mir).valid(),
                "valid return field failed");
        if (!result.canGenerateCode()) {
          for (const auto &d : result.diagnostics)
            std::cerr << d.code << ": " << d.message << '\n';
          continue;
        }
        const MirFunctionInstance *selected = nullptr;
        for (const auto &fn : result.mir.functionInstances()) {
          const auto *decl = result.semantics.findFunction(fn.declaration);
          if (decl && decl->qualifiedName == "pick")
            selected = &fn;
        }
        require(selected && selected->completeReturnBorrow,
                "missing precise return contract");
        if (!selected || !selected->completeReturnBorrow)
          continue;
        const auto &rows = selected->completeReturnBorrow->dependencies;
        require(rows.size() == (test.whole ? 2u : 1u),
                "wrong return supplier count");
        require(std::count_if(rows.begin(), rows.end(),
                              [](const auto &row) {
                                return row.sourceFields.empty();
                              }) == (test.whole ? 1 : 0),
                "wrong physical container eligibility");
        const auto part =
            std::find_if(rows.begin(), rows.end(), [](const auto &row) {
              return !row.sourceFields.empty();
            });
        require(part != rows.end() && part->sourceFields.size() == 1,
                "missing exact selected source");
        MirInstructionId stageId = 0;
        MirLoanId parentId = 0, childId = 0;
        MirPlaceId placeId = 0;
        SymbolId sibling = 0;
        for (const auto &block : selected->body.blocks)
          for (const auto &step : block.instructions)
            if (step.kind == MirInstructionKind::CallInput &&
                step.operands.size() == 1 &&
                step.operands.front().kind == MirOperandKind::Loan &&
                step.operands.front().place) {
              stageId = step.id;
              parentId = step.operands.front().loan;
              placeId = step.operands.front().place;
            }
        for (const auto &loan : selected->body.loans)
          if (loan.kind == MirLoanKind::Stored && loan.parent == parentId)
            childId = loan.id;
        const auto *parent = selected->body.findLoan(parentId);
        const auto *held =
            parent ? selected->body.findLoan(parent->storedDependency)
                   : nullptr;
        require(held && !held->designatedFields.empty() && part != rows.end() &&
                    part->sourceFields == held->designatedFields &&
                    part->origin == BorrowOriginKind::Argument &&
                    part->parameter == 0 &&
                    part->access == AccessMode::ReadOnly &&
                    part->resultFields.size() == 1,
                "selected row lost its exact source identity or permission");
        if (held && !held->additionalDependencies.empty() &&
            !held->additionalDependencies.front().designatedFields.empty())
          sibling =
              held->additionalDependencies.front().designatedFields.front();
        require(stageId && parentId && childId && placeId && sibling && held &&
                    !held->designatedFields.empty() &&
                    held->designatedFields.front() != sibling,
                "missing projected stage identities");
        if (!stageId || !parentId || !childId || !placeId || !sibling ||
            !held || held->designatedFields.empty() || part == rows.end())
          continue;
        const auto reject = [&](const auto &change, const char *message) {
          auto copy = result.mir;
          auto *fn = const_cast<MirFunctionInstance *>(
              copy.findFunctionInstance(selected->id));
          change(*fn);
          // The lifetime check refuses the sibling field. For the entry
          // authority and the contract of the result, only the identical code
          // shows that they are harmless.
          require(gti_test::refusedOrWithoutEffect(result, copy, message),
                  message);
        };
        const auto stage = [&](MirBody &body) -> MirInstruction & {
          for (auto &block : body.blocks)
            for (auto &step : block.instructions)
              if (step.id == stageId)
                return step;
          std::abort();
        };
        reject(
            [&](auto &fn) {
              stage(fn.body).operands.front().place = parent->source;
            },
            "whole shell substituted for field");
        reject(
            [&](auto &fn) { stage(fn.body).operands.front().loan = held->id; },
            "wrong entry authority accepted");
        reject(
            [&](auto &fn) {
              stage(fn.body).operands.front().type.referenceAccess =
                  AccessMode::Mutable;
            },
            "mutable stage through shared parameter accepted");
        reject(
            [&](auto &fn) {
              const_cast<MirLoan *>(fn.body.findLoan(childId))->parent = 0;
            },
            "missing exact parent accepted");
        reject(
            [&](auto &fn) {
              const_cast<MirLoan *>(fn.body.findLoan(childId))->access =
                  AccessMode::Mutable;
            },
            "mutable child through shared parameter accepted");
        if (!test.whole)
          reject(
              [&](auto &fn) {
                const_cast<MirPlace *>(fn.body.findPlace(placeId))
                    ->projections[1]
                    .field = sibling;
              },
              "sibling substituted for projected field accepted");
        if (!test.whole) {
          reject(
              [&](auto &fn) {
                fn.completeReturnBorrow->dependencies.front().sourceFields = {
                    sibling};
                fn.returnBorrowFields.front().sourceFields = {sibling};
              },
              "false sibling result contract accepted");
        }
        if (alias && test.whole) {
          bool checked = false;
          for (const auto &caller : result.mir.functionInstances()) {
            for (const auto &block : caller.body.blocks)
              for (const auto &call : block.instructions) {
                if (call.kind != MirInstructionKind::Call ||
                    call.functionTarget != selected->id || !call.loan ||
                    call.operands.size() != 1)
                  continue;
                MirInstructionId inputId = 0;
                MirLoanId aliasLoan = 0;
                MirPlaceId aliasPlace = 0;
                for (const auto &b : caller.body.blocks)
                  for (const auto &input : b.instructions)
                    if (input.kind == MirInstructionKind::CallInput &&
                        input.result == call.operands.front().value &&
                        input.operands.size() == 1) {
                      inputId = input.id;
                      aliasLoan = input.operands.front().loan;
                      aliasPlace = input.operands.front().place;
                    }
                const auto *authority = caller.body.findLoan(aliasLoan);
                const auto *group =
                    authority
                        ? caller.body.findLoan(authority->storedDependency)
                        : nullptr;
                require(inputId && aliasLoan && aliasPlace && group,
                        "missing alias address authority");
                if (!inputId || !aliasLoan || !aliasPlace || !group)
                  continue;
                checked = true;
                const auto mutate = [&](const auto &change,
                                        const char *message) {
                  auto copy = result.mir;
                  auto *body =
                      findMirBody(copy, {MirBodyKind::Function, caller.id});
                  for (auto &b : body->blocks)
                    for (auto &input : b.instructions)
                      if (input.id == inputId)
                        change(*body, input);
                  require(
                      gti_test::refusedOrWithoutEffect(result, copy, message),
                      message);
                };
                mutate(
                    [&](auto &, auto &input) {
                      input.operands.front().place = group->source;
                    },
                    "external referent substituted for alias shell");
                mutate(
                    [&](auto &, auto &input) {
                      input.operands.front().loan = group->id;
                    },
                    "external group substituted for alias authority");
                mutate(
                    [&](auto &, auto &input) {
                      input.operands.front().type.referenceAccess =
                          AccessMode::Mutable;
                    },
                    "alias operand upgraded permission");
                mutate(
                    [&](auto &body, auto &) {
                      auto *loan =
                          const_cast<MirLoan *>(body.findLoan(*call.loan));
                      loan->source = group->source;
                      loan->parent = 0;
                    },
                    "result substituted external owner for borrowed shell");
              }
          }
          require(checked, "whole alias case did not test a call");
        }
      }
    }
  }
  return failures;
}
