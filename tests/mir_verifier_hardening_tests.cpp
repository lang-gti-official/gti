// MIR verification is the authority on what reaches a backend. Each check
// forges one verified program the way its issue describes and requires
// verification to reject it, so no backend admits the malformed MIR.
#include "../src/compiler/mir_carrier_flow.h"
#include "mir_test_fixture.h"

#include <cstdlib>
#include <functional>

namespace {

template <typename T> T &writable(const T &value) {
  return const_cast<T &>(value);
}

// Each instruction of every function, constructor and destructor body.
void forEachInstruction(
    const lang::MirProgram &program,
    const std::function<void(const lang::MirInstruction &)> &visit) {
  const auto body = [&](const lang::MirBody &instructions) {
    for (const auto &block : instructions.blocks)
      for (const auto &instruction : block.instructions)
        visit(instruction);
  };
  for (const auto &function : program.functionInstances())
    body(function.body);
  for (const auto &constructor : program.constructorInstances())
    body(constructor.body);
}

// Issue #343: an integer literal must lie in its type's domain. Only the
// lexical magnitude of a signed minimum may exceed it, and only as the
// operand of a negation.
void checkIntegerLiteralRange() {
  const auto frontend = analyzeWithStandardLibrary(
      "literal-range.gti",
      "int32_t main() { int64_t v = 7; int8_t small = 9; int8_t low = -128;\n"
      "  int64_t grouped = -((9223372036854775808));\n"
      "  if (grouped != -9223372036854775807 - 1) { return 6; }\n"
      "  if (v < 0) { return 3; } if (small < 0) { return 4; }\n"
      "  return low == -128 ? 0 : 5; }\n");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#343 baseline with a signed minimum literal verifies");
  if (!frontend.canGenerateCode())
    return;
  const auto forged = [&](std::uint64_t from, std::uint64_t to) {
    auto malformed = frontend.mir;
    bool changed = false;
    forEachInstruction(malformed, [&](const lang::MirInstruction &instruction) {
      if (changed || instruction.operation != lang::MirOperation::Literal ||
          !instruction.literal)
        return;
      const auto *value = std::get_if<std::uint64_t>(&*instruction.literal);
      if (value == nullptr || *value != from)
        return;
      writable(instruction).literal = lang::Literal{to};
      changed = true;
    });
    expect(changed, "#343 forgery found its literal");
    return lang::verifyMirProgram(malformed).valid();
  };
  expect(!forged(7, 9223372036854775808ull),
         "#343 an Int64 literal of 2^63 that is not negated is rejected");
  expect(!forged(9, 1000), "#343 an Int8 literal of 1000 is rejected");
  expect(!forged(9, 128),
         "#343 the signed-minimum magnitude outside a negation is rejected");
}

// Issue #342: class traits and special-member status agree in both
// directions, and a deleted destructor belongs only to a lifecycle-free class.
void checkSpecialMemberPolicy() {
  const auto frontend = analyzeWithStandardLibrary("special-members.gti", R"(
struct Unique {
  int value;
  Unique(int value) : value(value) {}
  Unique(Unique& other) = delete;
  Unique(Unique&& other) = default;
};
struct Plain {
  int value;
  Plain(int value) : value(value) {}
};
int main() { Unique u{1}; Plain p{2}; return u.value + p.value - 3; }
)");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#342 baseline verifies");
  if (!frontend.canGenerateCode())
    return;
  std::size_t unique = 0, plain = 0;
  for (std::size_t index = 0; index < frontend.mir.classInstances().size();
       ++index) {
    const auto &instance = frontend.mir.classInstances()[index];
    if (instance.copyConstructor == lang::SpecialMemberStatus::Deleted &&
        instance.moveConstructor != lang::SpecialMemberStatus::Deleted &&
        !instance.traits.copyable && instance.traits.movable) {
      ++unique;
      auto malformed = frontend.mir;
      writable(malformed.classInstances()[index]).traits.copyable = true;
      expect(!lang::verifyMirProgram(malformed).valid(),
             "#342 a copyable trait with a deleted copy constructor is "
             "rejected");
    }
    if (instance.destructorStatus == lang::SpecialMemberStatus::Generated &&
        instance.copyConstructor == lang::SpecialMemberStatus::Generated &&
        instance.traits.copyable) {
      ++plain;
      auto malformed = frontend.mir;
      writable(malformed.classInstances()[index]).destructorStatus =
          lang::SpecialMemberStatus::Deleted;
      expect(!lang::verifyMirProgram(malformed).valid(),
             "#342 a deleted destructor on a live class is rejected");
    }
  }
  expect(unique != 0 && plain != 0, "#342 fixture has both class shapes");
}

// Issue #339: a projected place's recorded type is its root's type through
// every projection, for this-, binding-, temporary- and loan-rooted places.
void checkPlaceProjectionTypes() {
  const auto frontend =
      analyzeWithStandardLibrary("nested-field-permissions.gti",
                                 R"(
import std.utility;
struct Exclusive {
  mut int& value;
  Exclusive(mut int& source) : value(source) {}
};
struct Combined {
  int& input;
  mut Exclusive output;
  Combined(int& source, Exclusive target)
      : input(source), output(std::move(target)) {}
  int run() mut { output.value = input; return output.value; }
};
int main() {
  int a = 42; mut int b = 0;
  Exclusive item{b};
  mut Combined group{a, std::move(item)};
  return group.run() - 42;
}
)");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#339 baseline verifies");
  if (!frontend.canGenerateCode())
    return;
  std::size_t dereferences = 0, fields = 0;
  for (const auto &function : frontend.mir.functionInstances())
    for (std::size_t index = 0; index < function.body.places.size(); ++index) {
      const auto &place = function.body.places[index];
      if (place.root != lang::MirPlaceRootKind::This ||
          place.projections.size() != 3 ||
          place.projections[0].kind != lang::MirProjectionKind::Field ||
          place.projections[1].kind != lang::MirProjectionKind::Field ||
          place.projections[2].kind != lang::MirProjectionKind::Dereference)
        continue;
      const auto forged = [&](auto mutate) {
        auto malformed = frontend.mir;
        auto &body =
            writable(*malformed.findFunctionInstance(function.id)).body;
        mutate(writable(body.places[index]));
        return lang::verifyMirProgram(malformed).valid();
      };
      ++dereferences;
      expect(!forged([](lang::MirPlace &forgery) {
        forgery.projections.pop_back();
      }),
             "#339 a place that drops its trailing Dereference is rejected");
      ++fields;
      expect(!forged([](lang::MirPlace &forgery) {
        forgery.projections[1].field = 999999;
      }),
             "#339 a field its receiver does not declare is rejected");
    }
  expect(dereferences != 0 && fields != 0,
         "#339 fixture has this.<field>.<field>.* places");
}

// Issue #340: a stage-publishing field initializer cannot be completed by an
// untagged Initialize, including lexical fields whose stage is optional.
void checkConstructorFieldStages() {
  const auto path = std::filesystem::path(__FILE__).parent_path() /
                    "fixtures/issue_144_class_array_field.gti";
  std::ifstream input(path);
  const std::string source{std::istreambuf_iterator<char>(input), {}};
  const auto frontend = analyzeWithStandardLibrary(path.string(), source);
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#340 baseline verifies");
  if (!frontend.canGenerateCode())
    return;
  std::size_t stages = 0;
  for (const auto &constructor : frontend.mir.constructorInstances())
    for (const auto &block : constructor.body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::Initialize ||
            instruction.constructorInitializer == 0 ||
            instruction.info.type.kind != lang::SemanticType::Array)
          continue;
        ++stages;
        auto malformed = frontend.mir;
        const auto *changed = malformed.findConstructorInstance(constructor.id);
        for (const auto &candidateBlock : changed->body.blocks)
          for (const auto &candidate : candidateBlock.instructions)
            if (candidate.id == instruction.id)
              writable(candidate).constructorInitializer = 0;
        expect(!lang::verifyMirProgram(malformed).valid(),
               "#340 an untagged field array Initialize is rejected (" +
                   std::to_string(instruction.id) + ")");
      }
  expect(stages == 6, "#340 fixture stages all six class-array fields");
}

// Issue #341: a reference selected from a local payload carrier sources the
// carrier's field-less Stored loan place, which is provenance only. Reading
// the selected binding through that place instead must be rejected.
void checkProvenanceOnlyCarrierOwners() {
  const auto path = std::filesystem::path(__FILE__).parent_path() /
                    "fixtures/borrowed_enum_local_selection.gti";
  std::ifstream input(path);
  const std::string source{std::istreambuf_iterator<char>(input), {}};
  const auto frontend = analyzeWithStandardLibrary(path.string(), source);
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#341 baseline verifies");
  if (!frontend.canGenerateCode())
    return;
  std::size_t forged = 0;
  for (const auto &function : frontend.mir.functionInstances())
    for (const auto &place : function.body.places) {
      const auto *stored = place.root == lang::MirPlaceRootKind::Loan
                               ? function.body.findLoan(place.loan)
                               : nullptr;
      const auto selection =
          std::find_if(function.body.loans.begin(), function.body.loans.end(),
                       [&](const lang::MirLoan &loan) {
                         return loan.source == place.id &&
                                loan.referenceSelection &&
                                loan.carriers.size() == 1;
                       });
      if (stored == nullptr || stored->kind != lang::MirLoanKind::Stored ||
          stored->storedField != 0 || selection == function.body.loans.end())
        continue;
      auto malformed = frontend.mir;
      auto &body = writable(*malformed.findFunctionInstance(function.id)).body;
      bool changed = false;
      for (auto &block : body.blocks)
        for (auto &instruction : block.instructions) {
          if (changed || instruction.kind != lang::MirInstructionKind::Load ||
              instruction.operands.size() != 1)
            continue;
          const auto *operand =
              function.body.findPlace(instruction.operands.front().place);
          if (operand != nullptr &&
              operand->root == lang::MirPlaceRootKind::Binding &&
              operand->binding == selection->carriers.front() &&
              operand->projections.size() == 1 &&
              operand->projections.front().kind ==
                  lang::MirProjectionKind::Dereference &&
              operand->type == place.type) {
            instruction.operands.front().place = place.id;
            changed = true;
          }
        }
      if (!changed)
        continue;
      ++forged;
      expect(!lang::verifyMirProgram(malformed).valid(),
             "#341 reading through a provenance-only carrier owner place is "
             "rejected");
    }
  expect(forged >= 10, "#341 fixture exercises the carrier selections");
}

// A lambda's borrowing capture of a text view is a reference to the enclosing
// body's view, as a reference formal is to its caller's: its shell loan keeps
// that capture's own abstract text entry, never another capture's.
void checkBorrowCaptureTextEntries() {
  const auto frontend = analyzeWithStandardLibrary(
      "capture-text-entries.gti",
      "import std.string;\n"
      "int main() {\n"
      "  mut std::string_view first = \"one\";\n"
      "  std::string_view second = \"two\";\n"
      "  mut auto both = [mut &first, &second]() -> std::size_t {\n"
      "    first = \"three\";\n"
      "    return first.size() + second.size();\n"
      "  };\n"
      "  return both() == 8 ? 0 : 1;\n"
      "}\n");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "borrowing text captures verify");
  if (!frontend.canGenerateCode())
    return;
  std::size_t forged = 0;
  for (const auto &lambda : frontend.mir.lambdaInstances()) {
    std::vector<std::pair<std::size_t, lang::MirLoanId>> shells;
    for (const auto &loan : lambda.body.loans) {
      const auto *source = lambda.body.findPlace(loan.source);
      if (loan.entry && loan.kind == lang::MirLoanKind::Parameter &&
          loan.storedDependency != 0 && source != nullptr &&
          source->capture != 0)
        shells.emplace_back(loan.id - 1, loan.storedDependency);
    }
    if (shells.size() != 2)
      continue;
    const auto rejects = [&](std::size_t index, lang::MirLoanId dependency) {
      auto malformed = frontend.mir;
      auto &body = writable(*malformed.findLambda(lambda.id)).body;
      body.loans[shells[index].first].storedDependency = dependency;
      ++forged;
      return !lang::verifyMirProgram(malformed).valid();
    };
    for (std::size_t index = 0; index < shells.size(); ++index) {
      expect(rejects(index, 0),
             "a capture's text shell without its stored entry is rejected");
      expect(rejects(index, shells[1 - index].second),
             "a capture's text shell over another capture's entry is "
             "rejected");
    }
  }
  expect(forged == 4, "the fixture forges both capture text shells");
}

// A fresh text result borrows the selected view binding and retains exactly
// its stored owner, even if another parameter has the same type.
void checkTextReferenceOwners() {
  const auto frontend = analyzeWithStandardLibrary(
      "text-reference-owners.gti",
      "import std.memory;\n"
      "bool inspect(std::string_view a, std::string_view b) {\n"
      "  unsafe {\n"
      "    auto x = std::assume_string_view(nullptr, std::size_t(0), a);\n"
      "    auto y = std::assume_string_view(nullptr, std::size_t(0), b);\n"
      "    return x.empty() && y.empty();\n"
      "  }\n"
      "}\n"
      "int main() { return inspect(\"a\", \"b\") ? 0 : 1; }\n");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "text reference owners verify");
  if (!frontend.canGenerateCode())
    return;
  std::size_t forged = 0;
  for (std::size_t i = 0; i < frontend.mir.functionInstances().size(); ++i) {
    const auto &body = frontend.mir.functionInstances()[i].body;
    std::vector<const lang::MirLoan *> shells;
    for (const auto &loan : body.loans)
      if (loan.kind == lang::MirLoanKind::Stored && loan.storedDependency &&
          !loan.entry && !loan.escapes)
        shells.push_back(&loan);
    if (shells.size() != 2)
      continue;
    for (std::size_t j = 0; j < shells.size(); ++j) {
      for (auto dependency :
           {lang::MirLoanId{0}, shells[1 - j]->storedDependency}) {
        auto malformed = frontend.mir;
        auto &copy = writable(malformed.functionInstances()[i]).body;
        copy.loans[shells[j]->id - 1].storedDependency = dependency;
        ++forged;
        expect(!lang::verifyMirProgram(malformed).valid(),
               "a text reference owner cannot be dropped or swapped");
      }
    }
  }
  expect(forged == 4, "both text reference owners were forged");
}

// A lambda's borrowing capture of a local view of an owner borrows the view
// itself and keeps the owner its Stored loan protects, under that loan. The
// closure's loan must name both; dropping or redirecting the owner fails.
void checkBorrowedShellCaptureOwners() {
  const auto frontend = analyzeWithStandardLibrary(
      "capture-shell-owners.gti",
      "import std.string;\n"
      "int main() {\n"
      "  std::string owner{\"dynamic\"};\n"
      "  std::string_view view = owner.view();\n"
      "  auto size = [&view]() -> std::size_t { return view.size(); };\n"
      "  return size() == 7 ? 0 : 1;\n"
      "}\n");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "a borrowing capture of a borrowing view verifies");
  if (!frontend.canGenerateCode())
    return;
  std::size_t forged = 0;
  for (std::size_t function = 0;
       function < frontend.mir.functionInstances().size(); ++function) {
    const auto &body = frontend.mir.functionInstances()[function].body;
    for (const auto &loan : body.loans) {
      if (loan.kind != lang::MirLoanKind::Stored ||
          loan.additionalDependencies.size() != 1 ||
          loan.additionalDependencies.front().parent == 0)
        continue;
      const auto rejects = [&](const auto &change) {
        auto malformed = frontend.mir;
        auto &forgedBody =
            writable(malformed.functionInstances()[function]).body;
        change(forgedBody.loans[loan.id - 1]);
        ++forged;
        return !lang::verifyMirProgram(malformed).valid();
      };
      expect(rejects([](lang::MirLoan &closure) {
               closure.additionalDependencies.clear();
             }),
             "a closure without its captured view's owner is rejected");
      expect(rejects([](lang::MirLoan &closure) {
               closure.additionalDependencies.front().source = closure.source;
             }),
             "a closure naming the view, not its owner, is rejected");
      expect(rejects([](lang::MirLoan &closure) {
               closure.parent = closure.additionalDependencies.front().parent;
               closure.additionalDependencies.clear();
             }),
             "a closure borrowing the view under its owner's loan is "
             "rejected");
    }
  }
  expect(forged == 3, "the fixture forges the closure's owner dependency");
}

void checkNamedEnumPayloadOrigins() {
  const auto frontend = analyzeWithStandardLibrary("named-enum-payload.gti", R"(
import std.utility;
enum Inner<lifetime a> { none, pair(int&<a> first, int&<a> second) };
enum Outer<lifetime a> { none, wrapped(Inner<a> value) };
Inner<a> two<lifetime a>(int&<a> first, int&<a> second) {
  return Inner<a>::pair(first, second);
}
Outer<a> nested<lifetime a>(int&<a> first, int&<a> second) {
  auto inner = two(first, second);
  return Outer<a>::wrapped(std::move(inner));
}
int main() { int first = 3; int second = 7; auto outer = nested(first, second); return 0; }
)");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#1272 a named two-owner enum moves into a nested payload");
  if (!frontend.canGenerateCode())
    return;
  lang::HirFunctionInstanceId owner = 0;
  lang::MirInstructionId move = 0;
  lang::MirInstructionId stage = 0;
  lang::MirLoanId named = 0;
  lang::MirLoanId result = 0;
  lang::MirValueId payload = 0;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto *info = frontend.semantics.findFunction(function.declaration);
    if (!info || info->qualifiedName != "nested")
      continue;
    owner = function.id;
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind == lang::MirInstructionKind::Move)
          move = instruction.id;
        if (instruction.kind == lang::MirInstructionKind::CallInput &&
            instruction.info.type.kind == lang::SemanticType::Enum)
          stage = instruction.id;
        if (instruction.operation == lang::MirOperation::PayloadConstruct) {
          result = instruction.loan.value_or(0);
          payload = instruction.result.value_or(0);
        }
      }
    for (const auto &loan : function.body.loans)
      if (loan.kind == lang::MirLoanKind::Stored && !loan.entry &&
          !loan.carriers.empty())
        named = loan.id;
  }
  expect(owner && move && stage && named && result && payload,
         "#1272 fixture has the exact named Move and payload group");
  if (!owner || !move || !stage || !named || !result || !payload)
    return;
  const auto instruction =
      [](lang::MirBody &body,
         lang::MirInstructionId id) -> lang::MirInstruction & {
    for (auto &block : body.blocks)
      for (auto &candidate : block.instructions)
        if (candidate.id == id)
          return candidate;
    std::abort();
  };
  const auto reject = [&](auto mutate, const char *message) {
    auto malformed = frontend.mir;
    auto &body = writable(malformed.findFunctionInstance(owner)->body);
    mutate(body);
    expect(lang::rebuildMirValueUses(body),
           "#1272 a forged origin keeps a coherent value-use index");
    expect(!lang::verifyMirProgram(malformed).valid(), message);
  };
  reject([&](auto &body) { writable(*body.findLoan(named)).carriers.clear(); },
         "#1272 missing named carrier identity is rejected");
  reject(
      [&](auto &body) {
        auto duplicate = *body.findLoan(named);
        duplicate.id = body.loans.size() + 1;
        body.loans.push_back(std::move(duplicate));
      },
      "#1272 ambiguous retained groups are rejected");
  reject(
      [&](auto &body) {
        auto &group = writable(*body.findLoan(named));
        group.source = group.additionalDependencies.front().source;
      },
      "#1272 the primary owner must match reconstructed contents");
  reject(
      [&](auto &body) {
        writable(*body.findLoan(named)).additionalDependencies.clear();
      },
      "#1272 an omitted secondary owner is rejected");
  reject(
      [&](auto &body) {
        writable(*body.findLoan(named)).additionalDependencies.front().parent =
            0;
      },
      "#1272 a substituted secondary authority is rejected");
  reject(
      [&](auto &body) {
        writable(*body.findLoan(named)).additionalDependencies.front().access =
            lang::AccessMode::Mutable;
      },
      "#1272 a secondary permission upgrade is rejected");
  reject(
      [&](auto &body) {
        writable(*body.findLoan(named))
            .additionalDependencies.front()
            .conditions.clear();
      },
      "#1272 a missing secondary tag condition is rejected");
  reject(
      [&](auto &body) { writable(*body.findLoan(named)).storedDependency = 1; },
      "#1272 a hidden retained dependency is rejected");
  reject([&](auto &body) { writable(*body.findLoan(named)).storedField = 1; },
         "#1272 a stored-field group is not a named whole-enum group");
  reject(
      [&](auto &body) {
        writable(*body.findLoan(result)).additionalDependencies.clear();
        writable(*body.findValue(payload))
            .borrowDependencies->dependencies.resize(1);
      },
      "#1272 the outer payload cannot omit its secondary owner");
  reject(
      [&](auto &body) {
        writable(*body.findLoan(result)).conditions.front().variant = 0;
        writable(*body.findValue(payload))
            .borrowDependencies->dependencies.front()
            .conditions.front()
            .variant = 0;
      },
      "#1272 the exact outer active alternative is retained");
  reject(
      [&](auto &body) {
        auto &fields = writable(*body.findLoan(result)).designatedFields;
        fields.erase(fields.begin());
        auto &annotated = writable(*body.findValue(payload))
                              .borrowDependencies->dependencies.front()
                              .designatedFields;
        annotated.erase(annotated.begin());
      },
      "#1272 the outer payload field prefix cannot disappear");
  reject([&](auto &body) { ++instruction(body, move).hirValue; },
         "#1272 the stage must identify its exact Move producer");
  reject(
      [&](auto &body) {
        auto projected =
            *body.findPlace(instruction(body, move).operands.front().place);
        projected.id = body.places.size() + 1;
        projected.projections.push_back(
            {.kind = lang::MirProjectionKind::Field,
             .field = body.findLoan(named)->designatedFields.front()});
        body.places.push_back(std::move(projected));
        instruction(body, move).operands.front().place = body.places.back().id;
      },
      "#1272 a projected place cannot substitute for the whole named enum");
  reject(
      [&](auto &body) {
        lang::MirValue missing;
        missing.id = body.values.size() + 1;
        missing.sourceValue = instruction(body, stage).hirValue;
        missing.info = instruction(body, stage).info;
        body.values.push_back(missing);
        instruction(body, stage).operands.front().value = missing.id;
      },
      "#1272 unknown staged contents cannot be replaced by retained claims");
  reject(
      [&](auto &body) {
        instruction(body, stage).callInputKind =
            lang::HirCallInputKind::MoveValue;
      },
      "#1272 owned transfer staging cannot borrow the passive named exception");
  reject(
      [&](auto &body) {
        lang::MirInstructionId next = 1;
        for (const auto &block : body.blocks)
          for (const auto &item : block.instructions)
            next = std::max(next, item.id + 1);
        for (auto &block : body.blocks) {
          const auto at =
              std::find_if(block.instructions.begin(), block.instructions.end(),
                           [&](const auto &item) { return item.id == move; });
          if (at == block.instructions.end())
            continue;
          lang::MirInstruction end;
          end.id = next;
          end.kind = lang::MirInstructionKind::EndBorrow;
          end.loan = named;
          block.instructions.insert(at, end);
          break;
        }
      },
      "#1272 historical matching claims cannot revive an ended source group");
}

// A borrowed carrier returned through a reference formal's stored reference
// publishes the formal's entry Stored group as its stored dependency, from
// the formal's Parameter loan, which retires at once. Each fact is required.
void checkStoredCarrierReferenceReturns() {
  const auto frontend = analyzeWithStandardLibrary(
      "stored-carrier-reference-return.gti",
      "class Box { public: mut int n; Box(int n) : n(n) {} };\n"
      "class X { public: Box& b; X(Box& b) : b(b) {}\n"
      "  int get() { return this.b.n; } };\n"
      "class Y { public: X& x; Y(X& x) : x(x) {} };\n"
      "class W { public: Y& y; W(Y& y) : y(y) {} };\n"
      "X& direct(W& w) { return w.y.x; }\n"
      "X& aliased(W& w) { Y& m = w.y; X& r = m.x; return r; }\n"
      "int main() { Box o = Box(1); X x = X(o); Y y = Y(x); W w = W(y);\n"
      "  return direct(w).get() + aliased(w).get() - 2; }\n");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "a stored carrier reference return verifies");
  if (!frontend.canGenerateCode())
    return;
  std::size_t direct = 0, aliased = 0;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto &body = function.body;
    for (std::size_t blockIndex = 0; blockIndex < body.blocks.size();
         ++blockIndex)
      for (std::size_t index = 0;
           index + 1 < body.blocks[blockIndex].instructions.size(); ++index) {
        const auto &instruction = body.blocks[blockIndex].instructions[index];
        const auto *produced =
            instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
        if (instruction.kind != lang::MirInstructionKind::Borrow ||
            produced == nullptr ||
            produced->kind != lang::MirLoanKind::Return ||
            instruction.operands.size() != 1)
          continue;
        const auto *shell = body.findLoan(instruction.operands.front().loan);
        const auto *runtime =
            body.findPlace(instruction.operands.front().place);
        if (shell == nullptr || shell->kind != lang::MirLoanKind::Parameter ||
            shell->storedDependency == 0 ||
            produced->storedDependency != shell->storedDependency ||
            runtime == nullptr)
          continue;
        const bool viaAlias = runtime->projections.size() == 1;
        ++(viaAlias ? aliased : direct);
        const auto rejects = [&](const auto &change) {
          auto malformed = frontend.mir;
          auto &forged =
              writable(*malformed.findFunctionInstance(function.id)).body;
          change(forged, forged.blocks[blockIndex].instructions);
          return !lang::verifyMirProgram(malformed).valid();
        };
        const auto returned = produced->id;
        const auto group = shell->storedDependency;
        const auto parameter = shell->id;
        const auto runtimeId = runtime->id;
        expect(rejects([&](lang::MirBody &forged, auto &) {
                 forged.loans[returned - 1].storedDependency = 0;
               }),
               "a carrier return without its entry group is rejected");
        expect(rejects([&](lang::MirBody &forged, auto &) {
                 forged.loans[returned - 1].storedDependency = parameter;
               }),
               "a carrier return naming the formal's own shell is rejected");
        expect(rejects([&](lang::MirBody &forged, auto &) {
                 forged.loans[returned - 1].storedDependency = 0;
                 forged.loans[parameter - 1].storedDependency = 0;
               }),
               "a carrier return and shell both without the group are "
               "rejected");
        expect(rejects([&](lang::MirBody &, auto &instructions) {
                 instructions.erase(instructions.begin() +
                                    static_cast<std::ptrdiff_t>(index + 1));
               }),
               "a carrier return that keeps the formal's shell live is "
               "rejected");
        expect(rejects([&](lang::MirBody &forged, auto &) {
                 forged.loans[group - 1].designatedFields = {999999};
               }),
               "a carrier return across an undeclared stored reference is "
               "rejected");
        if (!viaAlias)
          expect(rejects([&](lang::MirBody &forged, auto &) {
                   auto &place = forged.places[runtimeId - 1];
                   place.projections.erase(place.projections.begin() + 1,
                                           place.projections.end() - 1);
                 }),
                 "a carrier return that skips the stored reference is "
                 "rejected");
      }
  }
  expect(direct == 1 && aliased == 1,
         "the fixture publishes a direct and an aliased carrier return");
}

void checkByValueStoredFieldAliasReturn() {
  const auto frontend = analyzeWithStandardLibrary("stored-field-alias.gti", R"(
struct Pair<lifetime a, lifetime b> {
  int&<a> first;
  int&<b> second;
  Pair(int&<a> x, int&<b> y) : first(x), second(y) {}
};
int&<a> relay<lifetime a, lifetime b>(Pair<a, b> pair) {
  int& kept = pair.first;
  int other = pair.second;
  if (other != 0) { return kept; }
  return kept;
}
int main() { int x = 17; int y = 23; return relay(Pair<_, _>(x, y)) - 17; }
)");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#1221 a local alias publishes its by-value formal's stored field");
  if (!frontend.canGenerateCode())
    return;

  auto malformed = frontend.mir;
  for (const auto &function : malformed.functionInstances()) {
    auto &body = writable(function).body;
    for (auto &block : body.blocks)
      for (auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::Borrow ||
            !instruction.loan || instruction.operands.size() != 1)
          continue;
        const auto *loan = body.findLoan(*instruction.loan);
        auto &operand = instruction.operands.front();
        const auto *parent = body.findLoan(operand.loan);
        const auto *source = body.findPlace(operand.place);
        if (!loan || loan->kind != lang::MirLoanKind::Local || !source ||
            !parent || !parent->entry ||
            parent->kind != lang::MirLoanKind::Stored ||
            parent->additionalDependencies.size() != 1)
          continue;
        const auto &secondary = parent->additionalDependencies.front();
        const auto other = std::find_if(
            body.places.begin(), body.places.end(), [&](const auto &place) {
              return place.binding == source->binding &&
                     place.type == source->type &&
                     place.projections.size() == 2 &&
                     secondary.designatedFields.size() == 1 &&
                     place.projections.front().field ==
                         secondary.designatedFields.front() &&
                     place.projections.back().kind ==
                         lang::MirProjectionKind::Dereference;
            });
        if (other == body.places.end())
          continue;

        operand.place = other->id;
        expect(
            !lang::verifyMirProgram(malformed).valid(),
            "#1221 the alias activation must use its declared field address");
        return;
      }
  }
  expect(false, "#1221 the fixture has both same-typed stored field addresses");
}

void checkOwnerlessTextTemporaryArguments() {
  const auto frontend =
      analyzeWithStandardLibrary("ownerless-text-argument.gti", R"(
import std.string_view;
int inspect(std::string_view& value) { return int(value.size()); }
std::string_view relay(std::string_view first, std::string_view second) {
  return first;
}
int ignore(std::string_view value) { return 0; }
int selected(bool choose, std::string_view external) {
  int size = int(external.size());
  [[discard]] ignore(external);
  return inspect(relay(choose ? "he" : "hi", "wo")) + size;
}
int main() {
  mut std::string_view external = "other";
  return selected(true, external) - 7;
}
)");
  expect(frontend.canGenerateCode() &&
             lang::verifyMirProgram(frontend.mir).valid(),
         "#1268 an independently ownerless text producer verifies");
  if (!frontend.canGenerateCode())
    return;
  auto baseline = frontend.mir;
  // Broaden this relay's conservative declaration contract to both inputs.
  // Keep effects coherent so the positive MIR control independently verifies.
  lang::HirFunctionInstanceId relay = 0;
  for (const auto &function : baseline.functionInstances())
    if (function.returnType == lang::SemanticType::StringView &&
        function.parameterTypes ==
            std::vector<lang::SemanticType>{lang::SemanticType::StringView,
                                            lang::SemanticType::StringView}) {
      relay = function.id;
      writable(function).returnBorrowParameters = {0, 1};
    }
  forEachInstruction(baseline, [&](const auto &instruction) {
    if (instruction.functionTarget == relay)
      writable(instruction).borrowArguments = {0, 1};
  });
  const auto effects = lang::deriveMirProgramEffectSummaries(baseline);
  for (std::size_t index = 0; index < baseline.functionInstances().size();
       ++index)
    writable(baseline.functionInstances()[index]).effectSummary =
        effects.functions[index];
  const auto baselineVerification = lang::verifyMirProgram(baseline);
  expect(relay && baselineVerification.valid(),
         "#1268 a conservative two-supplier contract verifies");
  if (!baselineVerification.valid()) {
    for (const auto &error : baselineVerification.errors)
      std::cerr << error.message << '\n';
    return;
  }
  lang::HirFunctionInstanceId selected = 0;
  lang::MirInstructionId producer = 0;
  lang::MirInstructionId supplier = 0;
  lang::MirValueId external = 0;
  lang::MirLoanId entry = 0;
  for (const auto &function : baseline.functionInstances()) {
    if (function.parameterTypes.size() != 2 ||
        function.parameterTypes[0] != lang::SemanticType::Bool ||
        function.parameterTypes[1] != lang::SemanticType::StringView)
      continue;
    selected = function.id;
    const auto &body = function.body;
    for (const auto &loan : body.loans)
      if (loan.entry && loan.kind == lang::MirLoanKind::Stored)
        entry = loan.id;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.info.type == lang::SemanticType::StringView &&
            instruction.operands.size() == 1) {
          const auto *place = body.findPlace(instruction.operands[0].place);
          if (instruction.kind == lang::MirInstructionKind::Load && place &&
              place->root == lang::MirPlaceRootKind::Binding &&
              place->binding == function.parameterBindings[1])
            external = instruction.result.value_or(0);
        }
        if (instruction.kind == lang::MirInstructionKind::Call &&
            instruction.info.type == lang::SemanticType::StringView &&
            !instruction.loan && !instruction.operands.empty()) {
          producer = instruction.id;
          const auto index = instruction.borrowArguments.empty()
                                 ? instruction.borrowArgument
                                 : instruction.borrowArguments.back();
          const auto value = instruction.operands[index].value;
          for (const auto &inputBlock : body.blocks)
            for (const auto &input : inputBlock.instructions)
              if (input.result == value)
                supplier = input.id;
        }
      }
  }
  expect(selected && producer && supplier && external && entry,
         "#1268 fixture has an exact producer and an external supplier");
  if (!selected || !producer || !supplier || !external || !entry) {
    std::cerr << "#1268 fixture ids: function=" << selected
              << " producer=" << producer << " supplier=" << supplier
              << " external=" << external << " entry=" << entry << '\n';
    return;
  }
  const auto reject = [&](auto mutate, const char *message) {
    auto malformed = baseline;
    auto *function = const_cast<lang::MirFunctionInstance *>(
        malformed.findFunctionInstance(selected));
    mutate(malformed, function->body);
    expect(lang::rebuildMirValueUses(function->body),
           "#1268 a mutation preserves its value-use index");
    const auto result = lang::verifyMirProgram(malformed);
    const bool rejected = std::any_of(
        result.errors.begin(), result.errors.end(), [](const auto &error) {
          return error.message.find(
                     "temporary argument input does not match") !=
                 std::string::npos;
        });
    expect(rejected, message);
    if (!rejected) {
      std::cerr << "#1268 mutation valid=" << result.valid() << '\n';
      for (const auto &error : result.errors)
        std::cerr << error.message << '\n';
    }
  };
  const auto input = [&](lang::MirBody &body) -> lang::MirInstruction & {
    for (auto &block : body.blocks)
      for (auto &instruction : block.instructions)
        if (instruction.id == supplier)
          return instruction;
    std::abort();
  };
  reject(
      [&](auto &program, auto &body) {
        input(body).operands[0].value = external;
        expect(lang::rebuildMirValueUses(body),
               "#1268 the external supplier has a coherent use index");
        const auto flow = lang::deriveMirCarrierFlow(body, &program);
        const auto fact = flow.reads.find(supplier);
        expect(fact != flow.reads.end() && fact->second &&
                   !fact->second->empty(),
               "#1268 only the secondary supplier carries an external owner");
      },
      "#1268 a nonempty external supplier is not ownerless");
  reject(
      [&](auto &program, auto &body) {
        lang::MirValue missing;
        missing.id = body.values.size() + 1;
        missing.info = input(body).info;
        missing.sourceValue = input(body).hirValue;
        body.values.push_back(missing);
        input(body).operands[0].value = missing.id;
        expect(lang::rebuildMirValueUses(body),
               "#1268 the typed missing producer has a coherent use index");
        const auto flow = lang::deriveMirCarrierFlow(body, &program);
        const auto fact = flow.reads.find(supplier);
        expect(fact != flow.reads.end() && !fact->second,
               "#1268 the secondary supplier independently has unknown facts");
      },
      "#1268 an unknown secondary supplier is not ownerless");
  reject(
      [&](auto &program, auto &body) {
        input(body).operands[0].value = external;
        lang::MirInstructionId next = 1;
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions)
            next = std::max(next, instruction.id + 1);
        for (auto &block : body.blocks) {
          const auto at =
              std::find_if(block.instructions.begin(), block.instructions.end(),
                           [&](const auto &instruction) {
                             return instruction.id == supplier;
                           });
          if (at != block.instructions.end()) {
            lang::MirInstruction end;
            end.id = next;
            end.kind = lang::MirInstructionKind::EndBorrow;
            end.loan = entry;
            block.instructions.insert(at, end);
            break;
          }
        }
        expect(lang::rebuildMirValueUses(body),
               "#1268 the expired supplier has a coherent use index");
        const auto flow = lang::deriveMirCarrierFlow(body, &program);
        const auto fact = flow.unavailableReads.find(supplier);
        expect(fact != flow.unavailableReads.end() && fact->second &&
                   !fact->second->empty(),
               "#1268 the secondary supplier independently has expired facts");
      },
      "#1268 an expired supplier is not ownerless");
  reject([&](auto &, auto &body) { ++input(body).callInputIndex; },
         "#1268 the supplier must have its exact argument index");
  reject([&](auto &, auto &body) { ++input(body).callSite; },
         "#1268 the supplier must belong to its exact producing call");
  reject(
      [&](auto &, auto &body) {
        for (auto &block : body.blocks)
          for (auto &instruction : block.instructions)
            if (instruction.id == producer)
              instruction.borrowArguments.clear();
      },
      "#1268 a mismatched declared supplier set cannot certify ownerlessness");
  reject(
      [&](auto &program, auto &body) {
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions)
            if (instruction.id == producer) {
              auto *target = const_cast<lang::MirFunctionInstance *>(
                  program.findFunctionInstance(*instruction.functionTarget));
              target->definitionKind = lang::MirDefinitionKind::Declaration;
            }
      },
      "#1268 an unresolved producer cannot certify ownerlessness");
}

} // namespace

int main() {
  checkOwnerlessTextTemporaryArguments();
  checkByValueStoredFieldAliasReturn();
  checkStoredCarrierReferenceReturns();
  checkNamedEnumPayloadOrigins();
  checkTextReferenceOwners();
  checkBorrowedShellCaptureOwners();
  checkBorrowCaptureTextEntries();
  checkProvenanceOnlyCarrierOwners();
  checkConstructorFieldStages();
  checkPlaceProjectionTypes();
  checkIntegerLiteralRange();
  checkSpecialMemberPolicy();
  if (failures != 0)
    return 1;
  std::cout << "MIR verifier hardening tests passed\n";
}
