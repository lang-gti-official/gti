// Code generation takes some addresses from what a loan notes, and not from an
// instruction. With the lifetime checker in force, a note that does not agree
// with the instructions has to stop the build.
#include "../../src/compiler/mir_loan_records.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <utility>

using namespace lang;

namespace {

using Change = std::function<bool(MirBody &)>;

// Changes the first body in which `change` finds its loan, and looks for the
// reason of the refusal.
int refused(const std::string &name, const std::string &source,
            const Change &change, const std::string &reason) {
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  FrontendOptions options;
  const auto result = Frontend(options).analyze(
      name + ".gti", source, {(library / "prelude.gti").string()}, {},
      {library.string()});
  for (const auto &one : result.diagnostics)
    std::cerr << name << ": " << one.code << ": " << one.message << '\n';
  if (!result.mirValid || !result.mir.requiresNativeBorrowProof()) {
    std::cerr << "FAIL: " << name << ": the program has to be valid\n";
    return 1;
  }
  if (!lang::verifyMirProgram(result.mir).valid()) {
    std::cerr << "FAIL: " << name << ": its records have to be valid\n";
    return 1;
  }
  auto forged = result.mir;
  bool changed = false;
  for (auto &one : forged.functionInstances())
    if (!changed && one.definitionKind == MirDefinitionKind::Source)
      changed = change(const_cast<MirBody &>(one.body));
  for (auto &one : forged.constructorInstances())
    if (!changed && one.definitionKind == MirDefinitionKind::Source)
      changed = change(const_cast<MirBody &>(one.body));
  if (!changed) {
    std::cerr << "FAIL: " << name << ": no loan of the wanted shape\n";
    return 1;
  }
  const auto verified = lang::verifyMirProgram(forged);
  if (std::ranges::any_of(verified.errors, [&](const auto &error) {
        return error.message.contains(reason);
      }))
    return 0;
  std::cerr << "FAIL: " << name << ": expected \"" << reason << "\"\n";
  for (const auto &error : verified.errors)
    std::cerr << "  " << error.message << '\n';
  return 1;
}

const std::string pair = R"(
mut int&<a> larger<lifetime a>(mut int&<a> x, mut int&<a> y) {
  if (x > y) { return x; }
  return y;
}
int main() {
  mut int c = 5;
  mut int d = 6;
  larger(c, d) = 7;
  return c * 10 + d - 57;
}
)";

// Finds two loans of the caller's.
std::pair<MirLoan *, MirLoan *> twoEntries(MirBody &body) {
  MirLoan *first = nullptr;
  for (auto &loan : body.loans) {
    if (!loan.entry || loan.kind == MirLoanKind::Stored)
      continue;
    if (first)
      return {first, &loan};
    first = &loan;
  }
  return {};
}

// `get` returns a copy of what the object behind a parameter holds. Its result
// borrows what is stored in that object, which no address in `get` designates.
const std::string copied = R"(
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
class K<lifetime a> {
  View<a> v;
public:
  K(View<a> v) : v(v) {}
  View<a>&<this> at() { return this.v; }
};
View<a> get<lifetime a>(K<a>& k, K<a>& l) {
  int first = k.at().value;
  int second = l.at().value;
  return k.at();
}
int main() {
  int g = 1;
  int h = 2;
  K<_> k{View<_>(g)};
  K<_> l{View<_>(h)};
  View<_> r = get(k, l);
  return r.value - 1;
}
)";

// The borrow of a copied element names no value; only the return does.
const std::string elements = R"(
import std.vector;
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
View<a> get<lifetime a>(std::vector<View<a>>& k, std::vector<View<a>>& l) {
  int first = k[0u64].value;
  int second = l[0u64].value;
  if (first == second) { return l[0u64]; }
  return k[0u64];
}
int main() {
  int g = 1;
  int h = 2;
  mut std::vector<View<_>> k{};
  mut std::vector<View<_>> l{};
  k.push_back(View<_>(g));
  l.push_back(View<_>(h));
  View<_> r = get(k, l);
  return r.value - 1;
}
)";

// The instruction that notes what a returned copy borrows, the load of the
// copy, the place it reads and the loan below that place.
struct Copied {
  MirInstruction *note = nullptr;
  MirInstruction *load = nullptr;
  MirPlace *place = nullptr;
  MirLoan *through = nullptr;
};

Copied findCopied(MirBody &body) {
  for (auto &block : body.blocks)
    for (auto &note : block.instructions) {
      if (note.kind != MirInstructionKind::Borrow || !note.loan ||
          note.operands.size() != 1 || note.operands.front().loan == 0 ||
          note.operands.front().place != 0 ||
          block.terminator.returnLoan != note.loan || !block.terminator.value)
        continue;
      const auto copy = block.terminator.value->value;
      for (auto &load : block.instructions)
        if (load.kind == MirInstructionKind::Load && load.result == copy) {
          auto &place = body.places[load.operands.front().place - 1];
          if (place.root == MirPlaceRootKind::Loan)
            return {&note, &load, &place, &body.loans[place.loan - 1]};
        }
    }
  return {};
}

int refusedCopies() {
  using Forge = std::function<bool(MirBody &, const Copied &)>;
  // Another loan made by a call, whose stored dependency is the same or not.
  const auto otherCall = [](MirBody &body, const Copied &found, bool same) {
    for (auto &loan : body.loans)
      if (!loan.entry && loan.storedDependency != 0 &&
          loan.id != found.through->id && loan.id != *found.note->loan &&
          loan.producedBy != found.note->hirValue &&
          (loan.storedDependency == found.through->storedDependency) == same)
        return &loan;
    return static_cast<MirLoan *>(nullptr);
  };
  const std::pair<std::string, Forge> forgeries[] = {
      // Also what the loan of `other.at()` depends on.
      {"copy-of-another-parameter",
       [&](MirBody &body, const Copied &found) {
         const auto *other = otherCall(body, found, false);
         if (!other)
           return false;
         found.note->operands.front().loan = other->storedDependency;
         return true;
       }},
      {"copy-of-the-parameter-itself",
       [](MirBody &, const Copied &found) {
         found.note->operands.front().loan = found.through->parent;
         return found.through->parent != 0;
       }},
      {"copy-read-through-another-object",
       [&](MirBody &body, const Copied &found) {
         const auto *other = otherCall(body, found, false);
         if (!other)
           return false;
         found.place->loan = other->id;
         return true;
       }},
      {"copy-read-for-another-expression",
       [&](MirBody &body, const Copied &found) {
         const auto *other = otherCall(body, found, true);
         if (!other)
           return false;
         found.place->loan = other->id;
         return true;
       }},
      {"copy-not-read-through-a-loan",
       [](MirBody &body, const Copied &found) {
         for (const auto &place : body.places)
           if (place.root != MirPlaceRootKind::Loan) {
             found.load->operands.front().place = place.id;
             return true;
           }
         return false;
       }},
      {"moved-value",
       [](MirBody &, const Copied &found) {
         found.load->operands.front().kind = MirOperandKind::Move;
         return true;
       }},
      {"value-that-is-not-loaded",
       [](MirBody &, const Copied &found) {
         found.load->kind = MirInstructionKind::Compute;
         return true;
       }},
      {"address-of-the-copy-is-read",
       [](MirBody &body, const Copied &found) {
         for (auto &block : body.blocks)
           if (block.terminator.returnLoan == *found.note->loan &&
               block.terminator.value) {
             block.terminator.value->loan = *found.note->loan;
             return true;
           }
         return false;
       }},
      {"address-of-the-copy-is-a-value",
       [](MirBody &, const Copied &found) {
         found.note->result = found.load->result;
         return true;
       }},
      {"address-of-the-copy-is-stored",
       [](MirBody &body, const Copied &found) {
         body.loans[*found.note->loan - 1].storedField = 1;
         return true;
       }},
  };
  int failures = 0;
  const auto check = [&](const std::string &name, const std::string &program,
                         const Forge &forge) {
    failures += refused(
        name, program,
        [&forge](MirBody &body) {
          const auto found = findCopied(body);
          return found.note && found.through && forge(body, found);
        },
        "is not borrowed from the loan of its value");
  };
  for (const auto &[name, forge] : forgeries) {
    check(name, copied, forge);
    check(name + "-element", elements, forge);
  }
  // The last return is right, and the first one has no borrow of its own, so
  // only the second return with one loan shows the mistake.
  check("copy-returned-twice", elements, [](MirBody &body, const Copied &) {
    MirBlock *earlier = nullptr;
    for (auto &block : body.blocks) {
      if (!block.terminator.returnLoan || !block.terminator.value)
        continue;
      if (!earlier) {
        earlier = &block;
        continue;
      }
      for (auto &instruction : earlier->instructions)
        if (instruction.kind == MirInstructionKind::Borrow &&
            instruction.loan == earlier->terminator.returnLoan)
          instruction.tombstone = true;
      earlier->terminator.returnLoan = block.terminator.returnLoan;
      return true;
    }
    return false;
  });
  return failures;
}

} // namespace

GTI_UNIT_TEST(mir_loan_records) {
  int failures = refusedCopies();
  failures += refused(
      "swapped-parameters", pair,
      [](MirBody &body) {
        const auto [first, second] = twoEntries(body);
        if (!second)
          return false;
        std::swap(first->source, second->source);
        return true;
      },
      "does not name the parameter that brings it in");
  failures += refused(
      "swapped-arguments", pair,
      [](MirBody &body) {
        const auto [first, second] = twoEntries(body);
        if (!second)
          return false;
        std::swap(first->carriers, second->carriers);
        return true;
      },
      "does not name the parameter that brings it in");
  // A field takes the reference that a call returns, not one of its inputs.
  failures += refused(
      "another-loan", R"(
mut int&<a> pick<lifetime a>(mut int&<a> x, mut int&<a> y, bool first) {
  if (first) { return x; }
  return y;
}
class One<lifetime a> {
public:
  mut int&<a> value;
  One(mut int&<a> x, mut int&<a> y) : value(pick(x, y, false)) {}
};
int main() {
  mut int c = 5;
  mut int d = 6;
  mut One<_> one{c, d};
  one.value = 1;
  return c * 10 + d - 51;
}
)",
      [](MirBody &body) {
        for (auto &block : body.blocks)
          for (auto &instruction : block.instructions) {
            if (instruction.kind != MirInstructionKind::Borrow ||
                !instruction.loan ||
                body.loans[*instruction.loan - 1].storedField == 0)
              continue;
            for (const auto &loan : body.loans)
              if (loan.entry && loan.id != instruction.operands.front().loan) {
                instruction.operands.front().loan = loan.id;
                return true;
              }
          }
        return false;
      },
      "is not borrowed from the loan of its value");
  // The address is the one of the borrowed place, and the judgment follows the
  // place that the return or the variable names.
  const auto otherField = [](MirBody &body) {
    for (auto &block : body.blocks)
      for (auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::Borrow ||
            instruction.result || !instruction.loan ||
            instruction.operands.size() != 1)
          continue;
        const MirPlace *lent =
            body.findPlace(instruction.operands.front().place);
        if (!lent || lent->projections.empty())
          continue;
        for (const auto &place : body.places)
          if (place.id != lent->id && place.type == lent->type &&
              place.root == lent->root && place.binding == lent->binding &&
              place.projections.size() == lent->projections.size()) {
            instruction.operands.front().place = place.id;
            return true;
          }
      }
    return false;
  };
  const std::string fields = R"(
struct Two {
  int first;
  int second;
  Two(int a, int b) : first(a), second(b) {}
};
)";
  failures += refused("another-returned-field", fields + R"(
int& through(Two& two) {
  int other = two.second;
  return two.first;
}
int main() { Two two{1, 2}; return through(two) - 1; }
)",
                      otherField, "does not borrow the place that its users");
  failures += refused("another-kept-field", fields + R"(
int main() {
  Two two{1, 2};
  int other = two.second;
  int& kept = two.first;
  return kept + other - 3;
}
)",
                      otherField, "does not borrow the place that its users");
  // A loop variable borrows what the iterator's reference designates.
  failures += refused(
      "another-element", R"(
import std.vector;
int main() {
  mut std::vector<int> v{}; v.push_back(1); v.push_back(2);
  for (mut int& x : v) { x = x + 1; }
  return v[0] + v[1] - 5;
}
)",
      [](MirBody &body) {
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions) {
            if (instruction.kind != MirInstructionKind::Borrow ||
                !instruction.loan || instruction.operands.size() != 1)
              continue;
            auto &loan = body.loans[*instruction.loan - 1];
            if (!mir_detail::referentBehindCarrier(
                    body, instruction.operands.front(), loan))
              continue;
            const auto &type = body.findPlace(loan.source)->type;
            for (const auto &place : body.places)
              if (place.id != loan.source && place.type == type) {
                loan.source = place.id;
                return true;
              }
          }
        return false;
      },
      "does not name the place that its first store keeps");
  // A borrow of a payload, and a borrow of that borrow, both keep its value.
  const std::string payloads = R"(
enum Reading { empty, item(mut int& value) };
int inspect(mut Reading a, mut Reading b) {
  mut int sum = 0;
  switch (a) {
  case Reading::item(mut auto& value): {
    auto& kept = value;
    sum = sum + kept;
    break;
  }
  case Reading::empty: sum = sum + 1; break;
  }
  switch (b) {
  case Reading::item(mut auto& value): {
    auto& kept = value;
    sum = sum + kept * 10;
    break;
  }
  case Reading::empty: sum = sum + 2; break;
  }
  return sum;
}
int main() {
  mut int x = 7;
  mut int y = 2;
  return inspect(Reading::item(x), Reading::item(y)) - 27;
}
)";
  for (const bool inherited : {false, true})
    failures += refused(
        inherited ? "another-inherited-payload" : "another-payload", payloads,
        [inherited](MirBody &body) {
          for (const auto &block : body.blocks)
            for (const auto &instruction : block.instructions) {
              if (instruction.kind != MirInstructionKind::Borrow ||
                  !instruction.loan || instruction.operands.size() != 1 ||
                  (instruction.operands.front().place == 0) != inherited)
                continue;
              auto &selection =
                  body.loans[*instruction.loan - 1].referenceSelection;
              if (!selection)
                continue;
              for (const auto &loan : body.loans)
                if (loan.referenceSelection &&
                    loan.referenceSelection->value != selection->value) {
                  selection->value = loan.referenceSelection->value;
                  return true;
                }
            }
          return false;
        },
        "has no exact stored-reference selection producer");
  return failures == 0 ? 0 : 1;
}
