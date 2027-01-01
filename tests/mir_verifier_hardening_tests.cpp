// MIR verification is the authority on what reaches a backend. Each check
// forges one verified program the way its issue describes and requires
// verification to reject it, so no backend admits the malformed MIR.
#include "../src/compiler/mir_carrier_flow.h"
#include "../src/compiler/mir_storage_effects.h"
#include "mir_test_fixture.h"
#include "verified_mir_test_access.h"

#include <cstdlib>
#include <functional>

namespace {

template <typename T> T &writable(const T &value) {
  return const_cast<T &>(value);
}

lang::FrontendResult analyzeEarlierRecords(const std::string &name,
                                           const std::string &source) {
  const auto library =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  auto result =
      gti_test::earlierRecords([&](const lang::FrontendOptions &options) {
        return lang::Frontend(options).analyze(
            name, source, {library / "prelude.gti"}, {}, {library});
      });
  if (!result.canGenerateCode())
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  return result;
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
             gti_test::verifyMir(frontend.mir).valid(),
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
    return gti_test::verifyMir(malformed).valid();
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
             gti_test::verifyMir(frontend.mir).valid(),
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
      expect(!gti_test::verifyMir(malformed).valid(),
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
      expect(!gti_test::verifyMir(malformed).valid(),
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
             gti_test::verifyMir(frontend.mir).valid(),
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
        return gti_test::verifyMir(malformed).valid();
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

// A view's clear aggregate trait cannot erase the exact Stored dependency
// its producer published. The temporary shell still belongs to that producer.
void checkTemporaryTextArgumentDependencies() {
  const auto frontend =
      analyzeWithStandardLibrary("temporary-text-arguments.gti", R"(
import std.string_view;
int observe(std::string_view& value) { return int(value.size()); }
int main() {
  std::string_view[2] values = {"hello", "world"};
  return observe(values[0].substr(0, 2)) +
         observe(values[1].substr(0, 3));
}
)");
  expect(frontend.canGenerateCode(),
         "#1111 temporary array view arguments verify");
  if (!frontend.canGenerateCode())
    return;
  const lang::MirFunctionInstance *owner = nullptr;
  std::vector<lang::MirLoanId> arguments;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto *declaration =
        frontend.semantics.findFunction(function.declaration);
    if (!declaration || declaration->qualifiedName != "main")
      continue;
    std::vector<lang::MirLoanId> found;
    for (const auto &loan : function.body.loans)
      if (loan.kind == lang::MirLoanKind::CallArgument && loan.storedDependency)
        found.push_back(loan.id);
    if (found.size() == 2) {
      owner = &function;
      arguments = std::move(found);
      break;
    }
  }
  expect(owner != nullptr, "both temporary text shells retain producer groups");
  if (!owner)
    return;
  const auto first = arguments.front();
  const auto second = arguments.back();
  const auto *place =
      owner->body.findPlace(owner->body.findLoan(first)->source);
  expect(place && !place->traits.containsBorrowedState,
         "the regression exercises a clear trait with a real Stored group");
  const auto rejected = [&](auto mutation) {
    auto forged = frontend.mir;
    auto *function = const_cast<lang::MirFunctionInstance *>(
        forged.findFunctionInstance(owner->id));
    mutation(function->body);
    expect(lang::rebuildMirValueUses(function->body),
           "temporary text mutation keeps a valid SSA use inventory");
    return !lang::verifyMirProgram(forged).valid();
  };
  expect(rejected([&](auto &body) {
           body.loans[first - 1].storedDependency =
               body.loans[second - 1].storedDependency;
         }),
         "a temporary text shell cannot retain another producer's group");
  expect(rejected([&](auto &body) {
           body.loans[first - 1].storedDependency = 0;
           expect(!lang::verifyMirBody(body).valid(),
                  "body verification independently requires the proven text "
                  "dependency despite its clear trait");
         }),
         "a temporary text shell cannot omit its producer dependency");
  expect(rejected([&](auto &body) {
           body.loans[first - 1].producedBy = body.loans[second - 1].producedBy;
         }),
         "a temporary text shell keeps its exact producing call identity");
  expect(rejected([&](auto &body) {
           lang::MirInstructionId next = 1;
           for (const auto &block : body.blocks)
             for (const auto &instruction : block.instructions)
               next = std::max(next, instruction.id + 1);
           for (auto &block : body.blocks)
             for (auto stage = block.instructions.begin();
                  stage != block.instructions.end(); ++stage)
               if (stage->kind == lang::MirInstructionKind::CallInput &&
                   stage->loan == first) {
                 block.instructions.insert(
                     stage, {.id = next,
                             .kind = lang::MirInstructionKind::EndBorrow,
                             .loan = body.loans[first - 1].storedDependency});
                 return;
               }
         }),
         "a producer dependency cannot end before its temporary argument");
}

// Issue #1213: constructor field copies preserve the completed CFG's current
// supplier groups instead of the prefix visible while lowering the first read.
void checkConstructorFieldCopies() {
  const auto frontend = analyzeEarlierRecords("constructor-copy.gti", R"(
class View<lifetime a> {
public:
  int&<a> value;
  View(int&<a> x) : value(x) {}
  int get() { return this.value; }
};
class C<lifetime a> {
public:
  mut View<a> item;
  mut int seen = 0;
  C(int&<a> x) : item(View<a>(x)) {
    for (mut int i = 0; i < 2; ++i) {
      View<a> copy = this.item;
      this.seen += copy.get();
      this.item = View<a>(x);
    }
    View<a> finalCopy = this.item;
    this.item = finalCopy;
  }
};
int main() { int x = 3; C<_> c{x}; return c.seen == 6 ? 0 : 1; }
)");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "#1213 completed constructor copy baseline verifies");
  if (!frontend.canGenerateCode())
    return;
  std::size_t loopCopies = 0;
  std::size_t copybacks = 0;
  std::size_t unknownCopies = 0;
  std::size_t formalExpiredCopies = 0;
  const auto copyFailure = [](const lang::MirVerificationResult &checked) {
    return std::any_of(
        checked.errors.begin(), checked.errors.end(), [](const auto &error) {
          return error.message == "constructor field copy lacks complete "
                                  "available shared contents";
        });
  };
  for (const auto &constructor : frontend.mir.constructorInstances()) {
    const auto flow =
        lang::deriveMirCarrierFlow(constructor.body, &frontend.mir);
    for (const auto &block : constructor.body.blocks)
      for (const auto &copy : block.instructions) {
        if (!lang::mirConstructorFieldCopy(constructor.body, copy))
          continue;
        const auto read = flow.reads.find(copy.id);
        if (read == flow.reads.end() || !read->second ||
            read->second->size() < 2)
          continue;
        ++loopCopies;
        const auto ended = flow.unavailableReads.find(copy.id);
        if (ended != flow.unavailableReads.end() && ended->second &&
            !ended->second->empty()) {
          for (const auto id : *ended->second) {
            const auto *loan = constructor.body.findLoan(id);
            const auto *source =
                loan ? constructor.body.findPlace(loan->source) : nullptr;
            const auto formal = std::find_if(
                constructor.body.places.begin(), constructor.body.places.end(),
                [&](const auto &place) {
                  return source &&
                         place.root == lang::MirPlaceRootKind::Binding &&
                         place.binding == source->binding &&
                         place.projections.empty() &&
                         place.initiallyAvailable &&
                         place.type.kind == lang::SemanticType::Reference &&
                         place.type.referenceAccess ==
                             lang::AccessMode::ReadOnly;
                });
            expect(loan && source && formal != constructor.body.places.end() &&
                       loan->access == lang::AccessMode::ReadOnly &&
                       !loan->escapes && loan->additionalDependencies.empty(),
                   "#1213 positive ended group has an exact readonly formal "
                   "referent");
            if (formal == constructor.body.places.end())
              continue;
            ++formalExpiredCopies;
            auto exclusive = frontend.mir;
            auto &exclusiveBody =
                writable(*exclusive.findConstructorInstance(constructor.id))
                    .body;
            exclusiveBody.places[formal->id - 1].type.referenceAccess =
                lang::AccessMode::Mutable;
            const auto exclusiveFlow =
                lang::deriveMirCarrierFlow(exclusiveBody, &exclusive);
            expect(exclusiveFlow.unavailableReads.at(copy.id) &&
                       std::find(
                           exclusiveFlow.unavailableReads.at(copy.id)->begin(),
                           exclusiveFlow.unavailableReads.at(copy.id)->end(),
                           id) !=
                           exclusiveFlow.unavailableReads.at(copy.id)->end(),
                   "#1213 mutable-formal mutation preserves the "
                   "unavailable-read precondition");
            expect(copyFailure(lang::verifyMirPersistentStorageLoanFlow(
                       exclusiveBody, constructor.id, {}, nullptr, nullptr, {},
                       &exclusive)),
                   "#1213 mutable formal cannot use the readonly referent "
                   "exception");
          }
        }
        // Both the initializer and the store on the loop backedge must reach
        // the SSA copy, its binding, and a subsequent store. A prefix-only
        // owner list would incorrectly lose the latter group.
        bool binding = false;
        for (const auto &consumerBlock : constructor.body.blocks)
          for (const auto &consumer : consumerBlock.instructions) {
            if (consumer.kind != lang::MirInstructionKind::Initialize ||
                !consumer.destination || consumer.operands.size() != 1 ||
                consumer.operands.front().kind != lang::MirOperandKind::Value ||
                consumer.operands.front().value != copy.result)
              continue;
            const auto inputs = flow.storeInputs.find(consumer.id);
            binding = inputs != flow.storeInputs.end() && inputs->second &&
                      *inputs->second == *read->second;
            for (const auto &readBlock : constructor.body.blocks)
              for (const auto &reload : readBlock.instructions) {
                if (reload.kind != lang::MirInstructionKind::Load ||
                    !reload.result || reload.operands.size() != 1 ||
                    reload.operands.front().kind !=
                        lang::MirOperandKind::Copy ||
                    reload.operands.front().place != consumer.destination)
                  continue;
                for (const auto &storeBlock : constructor.body.blocks)
                  for (const auto &store : storeBlock.instructions) {
                    if (store.kind != lang::MirInstructionKind::Assign ||
                        store.operands.size() != 1 ||
                        store.operands.front().kind !=
                            lang::MirOperandKind::Value ||
                        store.operands.front().value != reload.result)
                      continue;
                    const auto stored = flow.storeInputs.find(store.id);
                    expect(stored != flow.storeInputs.end() && stored->second &&
                               *stored->second == *read->second,
                           "#1213 exact copied-binding reload preserves all "
                           "store inputs");
                    ++copybacks;
                  }
              }
          }
        expect(binding,
               "#1213 exact Load SSA result initializes its copied binding");
        const auto rejectedLoan = [&](lang::MirLoanId id, const auto &change) {
          auto malformed = frontend.mir;
          auto &body =
              writable(*malformed.findConstructorInstance(constructor.id)).body;
          change(writable(*body.findLoan(id)));
          return !gti_test::verifyMir(malformed).valid();
        };
        for (const auto id : *read->second) {
          expect(rejectedLoan(id, [](auto &loan) { loan.source = 0; }),
                 "#1213 an unknown incoming supplier is rejected");
          expect(
              rejectedLoan(
                  id,
                  [](auto &loan) { loan.access = lang::AccessMode::Mutable; }),
              "#1213 live facts do not authorize duplicating mutable access");
          expect(rejectedLoan(
                     id, [](auto &loan) { loan.conditions.push_back({}); }),
                 "#1213 a guarded incoming supplier is not certified shared");
          expect(rejectedLoan(id,
                              [](auto &loan) {
                                loan.additionalDependencies.push_back({});
                              }),
                 "#1213 an unknown secondary supplier is rejected");
          expect(
              rejectedLoan(id, [](auto &loan) { loan.lifecycleBound = true; }),
              "#1213 lifecycle authority is not duplicated by field copy");
          // Corrupt the actual producer, rather than a cached read annotation.
          auto malformed = frontend.mir;
          auto &body =
              writable(*malformed.findConstructorInstance(constructor.id)).body;
          bool changed = false;
          bool lateProducer = false;
          for (auto &producerBlock : body.blocks)
            for (auto &producer : producerBlock.instructions)
              if (producer.loan == id &&
                  (producer.kind == lang::MirInstructionKind::Construct ||
                   producer.kind == lang::MirInstructionKind::Call ||
                   producer.kind == lang::MirInstructionKind::Borrow)) {
                producer.loan.reset();
                changed = true;
                lateProducer |=
                    producer.kind == lang::MirInstructionKind::Construct;
                if (producer.kind == lang::MirInstructionKind::Construct)
                  producer.constructorTarget.reset();
              }
          expect(changed, "#1213 each incoming group has an actual producer");
          if (changed)
            expect(
                !gti_test::verifyMir(malformed).valid(),
                "#1213 omitting a late producer group cannot certify a copy");
          if (lateProducer) {
            // Keep every original loan producer. Redirect the actual late
            // field store to a distinct, typed unresolved-call SSA value.
            // This tests unknown contents, not missing-loan inventory.
            auto unknownProgram = frontend.mir;
            auto &unknownBody =
                writable(
                    *unknownProgram.findConstructorInstance(constructor.id))
                    .body;
            lang::MirInstructionId next = 1;
            std::optional<lang::MirValueId> lateValue;
            lang::ExpressionInfo info;
            for (const auto &candidateBlock : unknownBody.blocks)
              for (const auto &candidate : candidateBlock.instructions) {
                next = std::max(next, candidate.id + 1);
                if (candidate.kind == lang::MirInstructionKind::Construct &&
                    candidate.loan == id) {
                  lateValue = candidate.result;
                  info = candidate.info;
                }
              }
            const auto value =
                static_cast<lang::MirValueId>(unknownBody.values.size() + 1);
            bool redirected = false;
            for (auto &candidateBlock : unknownBody.blocks) {
              for (auto it = candidateBlock.instructions.begin();
                   it != candidateBlock.instructions.end(); ++it) {
                if (it->kind != lang::MirInstructionKind::Assign ||
                    it->operands.size() != 1 ||
                    it->operands.front().kind != lang::MirOperandKind::Value ||
                    it->operands.front().value != lateValue)
                  continue;
                it->operands.front().value = value;
                lang::MirInstruction unresolved{
                    .id = next,
                    .kind = lang::MirInstructionKind::Call,
                    .result = value,
                    .info = info};
                candidateBlock.instructions.insert(it, std::move(unresolved));
                unknownBody.values.push_back(
                    {.id = value,
                     .info = info,
                     .definitionBlock = candidateBlock.id,
                     .definition = next});
                redirected = true;
                break;
              }
              if (redirected)
                break;
            }
            expect(redirected && lang::rebuildMirValueUses(unknownBody),
                   "#1213 unknown store has its own indexed SSA producer");
            const auto unknown =
                lang::deriveMirCarrierFlow(unknownBody, &unknownProgram);
            const auto current = unknown.reads.find(copy.id);
            expect(current != unknown.reads.end() && !current->second,
                   "#1213 an unknown backedge store yields an unknown "
                   "current read");
            if (current != unknown.reads.end() && !current->second) {
              ++unknownCopies;
              // The whole-program call contract separately rejects the
              // unresolved target. Exercise the owning contents gate directly.
              const auto checked = lang::verifyMirPersistentStorageLoanFlow(
                  unknownBody, constructor.id, {}, nullptr, nullptr, {},
                  &unknownProgram);
              expect(copyFailure(checked),
                     "#1213 unknown full-CFG contents hit the exact copy gate");
              expect(!gti_test::verifyMir(unknownProgram).valid(),
                     "#1213 unresolved-call store also fails whole-program "
                     "verification");
            }
          }
        }
      }
  }
  expect(loopCopies != 0, "#1213 fixture observes a full-CFG multi-group copy");
  expect(copybacks != 0, "#1213 fixture copies the exact local value back");
  expect(unknownCopies != 0, "#1213 unknown backedge gate is exercised");
  expect(formalExpiredCopies != 0,
         "#1213 readonly-formal ended-group exception is exercised");

  const auto latePath =
      std::filesystem::path(__FILE__).parent_path() /
      "ui/borrow/constructor_field_copies/loop_local_backedge.gti";
  std::ifstream lateInput(latePath);
  const std::string lateSource{std::istreambuf_iterator<char>(lateInput), {}};
  expect(!analyzeWithStandardLibrary(latePath.string(), lateSource)
              .canGenerateCode(),
         "#1213 a late local-owner store is refused");
  // The loan of the expired owner is a record of the earlier checker.
  lang::FrontendOptions earlier;
  earlier.borrowCheck.enforce = false;
  const auto library =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const auto expired = lang::Frontend(earlier).analyze(
      latePath.string(), lateSource, {library / "prelude.gti"}, {}, {library});
  std::size_t expiredCopies = 0;
  for (const auto &constructor : expired.mir.constructorInstances()) {
    const auto flow =
        lang::deriveMirCarrierFlow(constructor.body, &expired.mir);
    for (const auto &block : constructor.body.blocks)
      for (const auto &copy : block.instructions) {
        if (!lang::mirConstructorFieldCopy(constructor.body, copy))
          continue;
        const auto read = flow.reads.find(copy.id);
        const auto dead = flow.unavailableReads.find(copy.id);
        if (read == flow.reads.end() || !read->second ||
            dead == flow.unavailableReads.end() || !dead->second ||
            dead->second->empty())
          continue;
        const bool nonformal = std::any_of(
            dead->second->begin(), dead->second->end(), [&](auto id) {
              const auto *loan = constructor.body.findLoan(id);
              const auto *source =
                  loan ? constructor.body.findPlace(loan->source) : nullptr;
              return source &&
                     source->root == lang::MirPlaceRootKind::Binding &&
                     !source->initiallyAvailable;
            });
        if (!nonformal)
          continue;
        ++expiredCopies;
        expect(copyFailure(lang::verifyMirPersistentStorageLoanFlow(
                   constructor.body, constructor.id, {}, nullptr, nullptr, {},
                   &expired.mir)),
               "#1213 an unavailable local supplier hits the exact copy gate");
      }
  }
  expect(expiredCopies != 0,
         "#1213 source backedge produces a known expired nonformal supplier");

  const auto fields = analyzeEarlierRecords("constructor-copy-fields.gti", R"(
class Pair<lifetime a, lifetime b> {
public:
  int&<a> first;
  int&<b> second;
  Pair(int&<a> x, int&<b> y) : first(x), second(y) {}
  int sum() { return this.first + this.second; }
};
class C<lifetime a, lifetime b> {
public:
  mut Pair<a,b> item;
  mut int seen = 0;
  C(Pair<a,b> pair) : item(pair) {
    Pair<a,b> copy = this.item;
    this.seen = copy.sum();
    this.item = copy;
  }
};
int main() { int x=3; int y=7; C<_,_> c{Pair<_,_>(x,y)}; return c.seen-10; }
)");
  expect(fields.canGenerateCode() && gti_test::verifyMir(fields.mir).valid(),
         "#1213 two-field carrier copy verifies");
  if (!fields.canGenerateCode())
    return;
  std::size_t secondary = 0;
  for (const auto &constructor : fields.mir.constructorInstances())
    for (const auto &loan : constructor.body.loans) {
      if (loan.additionalDependencies.empty())
        continue;
      ++secondary;
      const auto rejected = [&](const auto &change) {
        auto malformed = fields.mir;
        auto &body =
            writable(*malformed.findConstructorInstance(constructor.id)).body;
        change(writable(*body.findLoan(loan.id)));
        return !gti_test::verifyMir(malformed).valid();
      };
      expect(
          rejected([](auto &group) { group.additionalDependencies.clear(); }),
          "#1213 actual stored groups cannot omit a reference field");
      expect(rejected([](auto &group) {
               group.additionalDependencies.front().designatedFields.clear();
             }),
             "#1213 a secondary supplier must keep its exact field identity");
      expect(rejected([](auto &group) {
               group.additionalDependencies.front().access =
                   lang::AccessMode::Mutable;
             }),
             "#1213 a shared copy cannot upgrade its secondary access");
    }
  expect(secondary != 0, "#1213 fixture retains both independent field owners");
}

// A fresh two-region factory result is moved through its exact prepared
// argument into an enum. Neither the staged value nor a secondary owner may
// be substituted merely because another live loan has the same type.
void checkFreshFactoryPayloadAncestry() {
  const auto frontend = analyzeEarlierRecords("fresh-factory-payload.gti", R"(
class Pair<lifetime a, lifetime b> {
  int&<a> first; int&<b> second;
public:
  Pair(int&<a> x, int&<b> y) : first(x), second(y) {}
  int sum() { return this.first + this.second; }
};
enum Choice<lifetime a, lifetime b> { none, some(Pair<a,b> value) };
Pair<a,b> make<lifetime a,lifetime b>(int&<a> x,int&<b> y) {
  return Pair<a,b>(x,y);
}
Choice<a,b> wrap<lifetime a,lifetime b>(int&<a> x,int&<b> y) {
  return Choice<a,b>::some(make(x,y));
}
int main() { int x=40; int y=2; auto c=wrap(x,y);
  switch(c) { case Choice::none: return 1;
    case Choice::some(auto& p): return p.sum()-42; }
}
)");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "#1273 the exact fresh factory payload verifies");
  if (!frontend.canGenerateCode())
    return;
  for (std::size_t function = 0;
       function < frontend.mir.functionInstances().size(); ++function) {
    const auto &body = frontend.mir.functionInstances()[function].body;
    for (const auto &block : body.blocks)
      for (const auto &stage : block.instructions) {
        if (stage.kind != lang::MirInstructionKind::CallInput ||
            stage.callInputKind !=
                lang::HirCallInputKind::MoveBorrowedTemporary ||
            !stage.result || stage.operands.size() != 1)
          continue;
        const lang::MirInstruction *payload = nullptr;
        const lang::MirInstruction *producer = nullptr;
        for (const auto &b : body.blocks)
          for (const auto &i : b.instructions) {
            if (i.result == stage.operands.front().value)
              producer = &i;
            if (i.enumVariant && i.operands.size() == 1 &&
                i.operands.front().value == *stage.result)
              payload = &i;
          }
        if (!producer || !payload || !producer->loan || !payload->loan)
          continue;
        const auto *source = body.findLoan(*producer->loan);
        const auto *result = body.findLoan(*payload->loan);
        if (!source || !result || source->additionalDependencies.size() != 1 ||
            result->additionalDependencies.size() != 1)
          continue;
        const auto rejects =
            [&](const std::function<void(lang::MirBody &)> &change) {
              auto malformed = frontend.mir;
              auto &copy =
                  writable(malformed.functionInstances()[function]).body;
              change(copy);
              return !gti_test::verifyMir(malformed).valid();
            };
        const auto instruction =
            [&](lang::MirBody &copy,
                lang::MirInstructionId id) -> lang::MirInstruction & {
          for (auto &b : copy.blocks)
            for (auto &i : b.instructions)
              if (i.id == id)
                return i;
          std::abort();
        };
        expect(rejects([&](auto &copy) {
                 copy.loans[result->id - 1].additionalDependencies.clear();
               }),
               "#1273 a missing secondary payload owner is rejected");
        expect(
            rejects([&](auto &copy) {
              copy.loans[result->id - 1].additionalDependencies.front().source =
                  result->source;
            }),
            "#1273 substituting the primary owner for the secondary is "
            "rejected");
        expect(rejects([&](auto &copy) {
                 copy.loans[result->id - 1]
                     .additionalDependencies.front()
                     .designatedFields = result->designatedFields;
               }),
               "#1273 a secondary owner mapped to the wrong field is rejected");
        expect(
            rejects([&](auto &copy) {
              copy.loans[result->id - 1].additionalDependencies.front().access =
                  lang::AccessMode::Mutable;
            }),
            "#1273 a secondary access upgrade is rejected");
        expect(rejects([&](auto &copy) {
                 copy.loans[result->id - 1].parent =
                     source->additionalDependencies.front().parent;
               }),
               "#1273 the wrong primary parent is rejected");
        expect(rejects([&](auto &copy) {
                 instruction(copy, stage.id).hirValue = payload->hirValue;
               }),
               "#1273 a stage claiming another producer is rejected");
        expect(rejects([&](auto &copy) {
                 instruction(copy, stage.id).lifecycle.clear();
               }),
               "#1273 a missing reparent event is rejected");
        expect(rejects([&](auto &copy) {
                 instruction(copy, payload->id).lifecycle.clear();
               }),
               "#1273 a missing prepared argument transfer is rejected");
        expect(rejects([&](auto &copy) {
                 instruction(copy, producer->id).loan.reset();
               }),
               "#1273 an unknown factory supplier is rejected");
        expect(rejects([&](auto &copy) {
                 instruction(copy, payload->id)
                     .operands.push_back(payload->operands.front());
               }),
               "#1273 a duplicate staged payload input is rejected");
        expect(rejects([&](auto &copy) {
                 instruction(copy, payload->id).operands.clear();
               }),
               "#1273 a missing staged payload input is rejected");
        expect(rejects([&](auto &copy) {
                 copy.loans[result->id - 1]
                     .additionalDependencies.front()
                     .conditions.clear();
               }),
               "#1273 a missing secondary variant guard is rejected");
        expect(rejects([&](auto &copy) {
                 instruction(copy, stage.id).preparedParameterDrop =
                     producer->successResultDrop;
               }),
               "#1273 a stage naming the source drop as its prepared drop is "
               "rejected");
        expect(rejects([&](auto &copy) {
                 copy.loans[source->id - 1].additionalDependencies.clear();
               }),
               "#1273 an incomplete factory dependency set is rejected");
        expect(rejects([&](auto &copy) {
                 std::optional<lang::MirInstruction> ended;
                 for (auto &b : copy.blocks) {
                   const auto found = std::find_if(
                       b.instructions.begin(), b.instructions.end(),
                       [&](const auto &i) {
                         return i.kind == lang::MirInstructionKind::EndBorrow &&
                                i.loan == source->parent;
                       });
                   if (found != b.instructions.end()) {
                     ended = *found;
                     b.instructions.erase(found);
                     break;
                   }
                 }
                 expect(ended.has_value(),
                        "#1273 the fixture ends its primary parent");
                 if (ended)
                   for (auto &b : copy.blocks) {
                     const auto found = std::find_if(
                         b.instructions.begin(), b.instructions.end(),
                         [&](const auto &i) { return i.id == payload->id; });
                     if (found != b.instructions.end()) {
                       b.instructions.insert(found, *ended);
                       break;
                     }
                   }
               }),
               "#1273 a parent ended before payload publication is rejected");
        return;
      }
  }
  expect(false, "#1273 the fixture contains the exact fresh two-region stage");
}

// Whether verification blames the source for a payload with unknown owners.
bool blamesPayload(const lang::MirProgram &program) {
  const auto verified = gti_test::verifyMir(program);
  return std::any_of(
      verified.errors.begin(), verified.errors.end(), [](const auto &error) {
        return error.borrow.kind ==
               lang::MirBorrowRejectionKind::PayloadUnresolvedBorrows;
      });
}

// A text store that the whole object's replacement overwrites cannot excuse a
// malformed payload: that failure stays an internal error.
void checkOverwrittenTextStoreIsNotBlamed() {
  const auto frontend =
      analyzeEarlierRecords("overwritten-text-payload.gti", R"(
import std.utility;
class One {
public:
  int& first; mut std::string_view text;
  One(int& x) : first(x), text("a") {}
};
enum Choice { none, some(One value) };
Choice wrap(int& x) {
  mut auto view = One(x);
  view.text = "b";
  view = One(x);
  return Choice::some(std::move(view));
}
int main() { int x=2; auto c=wrap(x);
  switch(c) { case Choice::none: return 1;
    case Choice::some(auto& p): return p.first-2; }
}
)");
  expect(frontend.canGenerateCode(),
         "#1274 an object replaced after a text store verifies");
  if (!frontend.canGenerateCode())
    return;
  auto malformed = frontend.mir;
  bool changed = false;
  for (auto &function : malformed.functionInstances()) {
    auto &body = writable(function).body;
    for (auto &block : body.blocks)
      for (auto &instruction : block.instructions)
        if (instruction.operation == lang::MirOperation::PayloadConstruct &&
            instruction.loan) {
          body.loans[*instruction.loan - 1].designatedFields.pop_back();
          changed = true;
        }
  }
  expect(changed && !gti_test::verifyMir(malformed).valid(),
         "#1274 a payload with a truncated owner path is rejected");
  expect(!blamesPayload(malformed),
         "#1274 an overwritten text store does not excuse a malformed payload");
}

// A named two-region object hands each owner to the payload with that owner's
// own parent, and a store into one of its fields keeps the object's proven
// owners only while the field holds no borrow or receives literal text.
void checkNamedCarrierPayloadAncestry() {
  const auto frontend = analyzeEarlierRecords("named-carrier-payload.gti", R"(
import std.utility;
class Pair<lifetime a, lifetime b> {
public:
  int&<a> first; int&<b> second; mut int count; mut std::string_view text;
  Pair(int&<a> x, int&<b> y) : first(x), second(y), count(0), text("a") {}
};
enum Choice<lifetime a, lifetime b> { none, some(Pair<a,b> value) };
Choice<a,b> wrap<lifetime a,lifetime b>(int&<a> x,int&<b> y) {
  mut auto view = Pair<a,b>(x,y);
  view.count = 3;
  view.text = "b";
  return Choice<a,b>::some(std::move(view));
}
int main() { int x=40; int y=2; auto c=wrap(x,y);
  switch(c) { case Choice::none: return 1;
    case Choice::some(auto& p): return p.first+p.second-42; }
}
)");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "#1273 a named two-region payload verifies");
  if (!frontend.canGenerateCode())
    return;
  for (std::size_t function = 0;
       function < frontend.mir.functionInstances().size(); ++function) {
    const auto &body = frontend.mir.functionInstances()[function].body;
    const lang::MirInstruction *payload = nullptr;
    const lang::MirInstruction *literal = nullptr;
    const lang::MirInstruction *count = nullptr;
    const lang::MirInstruction *text = nullptr;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.operation == lang::MirOperation::PayloadConstruct &&
            instruction.loan &&
            body.findLoan(*instruction.loan)->additionalDependencies.size() ==
                1)
          payload = &instruction;
        if (instruction.kind != lang::MirInstructionKind::Assign)
          continue;
        if (instruction.info.type.kind == lang::SemanticType::StringView)
          text = &instruction;
        else
          count = &instruction;
      }
    if (!payload || !text || !count)
      continue;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.result == text->operands.front().value)
          literal = &instruction;
    const auto &group = *body.findLoan(*payload->loan);
    const auto rejects =
        [&](const std::function<void(lang::MirBody &)> &change) {
          auto malformed = frontend.mir;
          change(writable(malformed.functionInstances()[function]).body);
          return !gti_test::verifyMir(malformed).valid();
        };
    const auto instruction =
        [](lang::MirBody &copy,
           lang::MirInstructionId id) -> lang::MirInstruction & {
      for (auto &block : copy.blocks)
        for (auto &candidate : block.instructions)
          if (candidate.id == id)
            return candidate;
      std::abort();
    };
    const auto &second = group.additionalDependencies.front();
    expect(group.source != second.source,
           "#1273 the fixture retains two independent owners");
    expect(rejects([&](auto &copy) {
             copy.loans[group.id - 1].additionalDependencies.clear();
           }),
           "#1273 a named payload missing its second owner is rejected");
    expect(rejects([&](auto &copy) {
             copy.loans[group.id - 1].additionalDependencies.front().source =
                 group.source;
           }),
           "#1273 a named payload repeating its first owner is rejected");
    expect(
        rejects([&](auto &copy) {
          std::swap(
              copy.loans[group.id - 1].source,
              copy.loans[group.id - 1].additionalDependencies.front().source);
        }),
        "#1273 a named payload with exchanged owners is rejected");
    expect(rejects([&](auto &copy) {
             copy.loans[group.id - 1].additionalDependencies.front().parent =
                 group.id;
           }),
           "#1273 a named payload with an invented parent is rejected");
    expect(literal && literal->operation == lang::MirOperation::Literal,
           "#1274 the fixture stores literal text");
    if (literal)
      expect(rejects([&](auto &copy) {
               instruction(copy, literal->id).operation =
                   lang::MirOperation::Identity;
             }),
             "#1274 stored text without a literal producer is rejected");
    // The same malformed owner set is the source's borrow error only when a
    // store that can hold a borrow reaches the payload.
    if (literal) {
      auto stored = frontend.mir;
      auto &copy = writable(stored.functionInstances()[function]).body;
      instruction(copy, literal->id).operation = lang::MirOperation::Identity;
      expect(blamesPayload(stored),
             "#1274 a reaching text store is reported as the source's error");
    }
    return;
  }
  expect(false, "#1273 the fixture contains the named two-region payload");
}

// A reference into an object that stores several references borrows the object.
// The object's group names the owners of those references, so the loan has to
// keep that group, and the group has to name each of them.
void checkResultInObjectWithSeveralReferences(const std::string &callee) {
  const auto frontend = analyzeEarlierRecords("several-references.gti", R"(
class Two<lifetime a, lifetime b> { public: mut int n = 1; int&<a> first; int&<b> second;
  Two(int&<a> first, int&<b> second) : first(first), second(second) {}
  static int& of(Two<_, _>& own) { return own.n; } };
int& own_of(Two<_, _>& own) { return own.n; }
int main() { int x=3; int y=4; int z=5; Two<_, _> own{x, y}; Two<_, _> other{y, z};
  int& r = )" + callee + R"((own); return r + other.n - 2; }
)");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "#1496 a reference into an object with two references verifies");
  if (!frontend.canGenerateCode())
    return;
  bool checked = false;
  for (std::size_t function = 0;
       function < frontend.mir.functionInstances().size(); ++function) {
    const auto &body = frontend.mir.functionInstances()[function].body;
    const auto rejects =
        [&](const std::function<void(lang::MirBody &)> &change) {
          auto malformed = frontend.mir;
          change(writable(malformed.functionInstances()[function]).body);
          return !gti_test::verifyMir(malformed).valid();
        };
    for (const auto &loan : body.loans) {
      if (loan.kind != lang::MirLoanKind::CallResult)
        continue;
      const auto *group = body.findLoan(loan.storedDependency);
      if (group == nullptr || group->additionalDependencies.empty())
        continue;
      checked = true;
      const auto index = loan.id - 1;
      const auto held = group->id - 1;
      const auto other = std::find_if(
          body.loans.begin(), body.loans.end(), [&](const auto &candidate) {
            return candidate.kind == lang::MirLoanKind::Stored &&
                   candidate.id != group->id;
          });
      expect(other != body.loans.end(), "#1496 the fixture has another group");
      expect(
          rejects([&](auto &copy) { copy.loans[index].storedDependency = 0; }),
          "#1496 the result cannot lose the object's group");
      if (other != body.loans.end())
        expect(rejects([&](auto &copy) {
                 copy.loans[index].storedDependency = other->id;
               }),
               "#1496 the result cannot name another object's group");
      expect(rejects(
                 [&](auto &copy) { copy.loans[index].source = group->source; }),
             "#1496 the result cannot borrow only what the object refers to");
      expect(rejects([&](auto &copy) {
               copy.loans[held].additionalDependencies.clear();
             }),
             "#1496 the object's group cannot forget one of two owners");
    }
  }
  expect(checked, "#1496 the fixture returns a reference into the object");
}

// A complete mixed enum result keeps the declaration's shared alternatives,
// not just the mutable formal's primary permission or the attached claim.
void checkMixedEnumResultContracts() {
  const auto frontend = analyzeEarlierRecords("mixed-enum-result.gti", R"(
enum Pair<lifetime a> { pair(int&<a> first, mut int&<a> second) };
Pair<a> make<lifetime a>(int&<a> first, mut int&<a> second) {
  return Pair<a>::pair(first, second);
}
Pair<a> relay<lifetime a>(int&<a> first, mut int&<a> second) {
  return make(first, second);
}
int main() {
  int first = 17; mut int second = 25;
  { auto pair = relay(first, second); }
  second = 9;
  return second - 9;
}
)");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "#1283 the mixed enum result retains all three declared rows");
  if (!frontend.canGenerateCode())
    return;

  const auto mutate = [&](const auto &change) {
    auto malformed = frontend.mir;
    bool changed = false;
    for (const auto &function : malformed.functionInstances()) {
      auto &body = writable(function).body;
      if (body.returnType.kind == lang::SemanticType::Enum)
        continue;
      for (auto &block : body.blocks)
        for (auto &instruction : block.instructions) {
          if (instruction.kind != lang::MirInstructionKind::Call ||
              !instruction.functionTarget || !instruction.loan ||
              !instruction.result ||
              instruction.info.type.kind != lang::SemanticType::Enum)
            continue;
          auto &loan = body.loans[*instruction.loan - 1];
          auto &value = body.values[*instruction.result - 1];
          if (loan.additionalDependencies.size() != 2 ||
              !value.borrowDependencies ||
              value.borrowDependencies->dependencies.size() != 3)
            continue;
          expect(loan.additionalDependencies.front().source != loan.source &&
                     loan.additionalDependencies.front().access ==
                         lang::AccessMode::ReadOnly &&
                     loan.additionalDependencies.back().source ==
                         loan.additionalDependencies.front().source &&
                     loan.additionalDependencies.back().access ==
                         lang::AccessMode::Mutable,
                 "#1283 the omitted row is the mutable input's shared OR "
                 "alternative");
          changed = true;
          change(body, instruction, loan, *value.borrowDependencies);
        }
    }
    expect(changed, "#1283 the forgery selected the mixed caller publication");
    return !gti_test::verifyMir(malformed).valid();
  };
  const auto alterSecondary = [](auto &loan, auto &fact, const auto &change) {
    const auto original = loan.additionalDependencies.front();
    change(loan.additionalDependencies.front());
    for (auto &dependency : fact.dependencies)
      if (dependency == original)
        change(dependency);
  };
  expect(mutate([&](auto &, auto &, auto &loan, auto &fact) {
           const auto removed = loan.additionalDependencies.front();
           loan.additionalDependencies.erase(
               loan.additionalDependencies.begin());
           std::erase(fact.dependencies, removed);
         }),
         "#1283 omitting a permitted secondary supplier is rejected");
  expect(mutate([&](auto &, auto &, auto &loan, auto &fact) {
           alterSecondary(loan, fact, [&](auto &dependency) {
             dependency.source = loan.source;
           });
         }),
         "#1283 replacing a secondary supplier with the primary is rejected");
  expect(mutate([&](auto &, auto &, auto &loan, auto &fact) {
           alterSecondary(loan, fact, [&](auto &dependency) {
             dependency.access = dependency.access == lang::AccessMode::ReadOnly
                                     ? lang::AccessMode::Mutable
                                     : lang::AccessMode::ReadOnly;
           });
         }),
         "#1283 changing a secondary field permission is rejected");
  expect(mutate([&](auto &, auto &, auto &loan, auto &fact) {
           alterSecondary(loan, fact, [&](auto &dependency) {
             dependency.designatedFields = {999999};
           });
         }),
         "#1283 publishing a secondary supplier under a different field is "
         "rejected");
  expect(mutate([&](auto &, auto &, auto &loan, auto &fact) {
           alterSecondary(loan, fact, [&](auto &dependency) {
             dependency.conditions.clear();
           });
         }),
         "#1283 a secondary supplier cannot lose its active-tag requirement");
  expect(mutate([&](auto &, auto &, auto &loan, auto &fact) {
           alterSecondary(loan, fact, [&](auto &dependency) {
             dependency.parent = 999999;
           });
         }),
         "#1283 an unavailable parent cannot authorize a secondary supplier");
  expect(mutate([&](auto &body, auto &, auto &loan, auto &) {
           body.places[loan.source - 1].foreignStorage = true;
         }),
         "#1283 foreign storage is not independent owned-address evidence");
  expect(mutate([&](auto &body, auto &, auto &loan, auto &) {
           body.places[loan.source - 1].projections.push_back(
               {.kind = lang::MirProjectionKind::RawDereference});
         }),
         "#1283 a forged raw address cannot become checked owned storage");

  auto recursive = frontend.mir;
  bool changed = false;
  for (const auto &function : recursive.functionInstances()) {
    if (function.returnType.kind != lang::SemanticType::Enum)
      continue;
    for (auto &block : writable(function).body.blocks)
      for (auto &instruction : block.instructions)
        if (instruction.kind == lang::MirInstructionKind::Call &&
            instruction.functionTarget &&
            instruction.info.type == function.returnType) {
          instruction.functionTarget = function.id;
          changed = true;
        }
  }
  expect(changed, "#1283 the recursive forgery selected the forwarding call");
  const auto rejected = gti_test::verifyMir(recursive);
  expect(!rejected.valid(),
         "#1283 an unresolved recursive claim cannot certify field mappings");
  expect(
      std::any_of(rejected.errors.begin(), rejected.errors.end(),
                  [](const auto &error) {
                    return error.message.find("composed borrow result") !=
                           std::string::npos;
                  }),
      "#1283 the recursive claim leaves the strict composed proof unavailable");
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
             gti_test::verifyMir(frontend.mir).valid(),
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
        expect(!gti_test::verifyMir(malformed).valid(),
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
             gti_test::verifyMir(frontend.mir).valid(),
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
      expect(!gti_test::verifyMir(malformed).valid(),
             "#341 reading through a provenance-only carrier owner place is "
             "rejected");
    }
  expect(forged >= 10, "#341 fixture exercises the carrier selections");
}

// Issue #1280: a hidden conditional descriptor is not its retained text owner.
// The result must preserve the complete current group, not the descriptor or
// another same-typed owner, and the staged read must remain exact and live.
void checkJoinedTextSupplierOwners() {
  const auto frontend = analyzeEarlierRecords("joined-text-suppliers.gti", R"(
import std.string;
int inspect(std::string_view& value) { return int(value.size()); }
int selected(bool choose) {
  std::string owner{"hello"};
  std::string other{"world"};
  return inspect((choose ? owner.view() : "world").substr(0, 2)) + int(other.size());
}
int main() { return selected(true) + selected(false) - 14; }
)");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "#1280 joined owner/literal supplier verifies");
  if (!frontend.canGenerateCode())
    return;
  for (std::size_t function = 0;
       function < frontend.mir.functionInstances().size(); ++function) {
    const auto &body = frontend.mir.functionInstances()[function].body;
    for (const auto &block : body.blocks)
      for (const auto &call : block.instructions) {
        if (call.kind != lang::MirInstructionKind::Call || !call.loan ||
            call.parameterTypes.empty() ||
            call.parameterTypes.front().kind !=
                lang::SemanticType::StringView ||
            call.borrowOrigin != lang::BorrowOriginKind::Argument ||
            call.operands.empty() ||
            call.operands.front().kind != lang::MirOperandKind::Value)
          continue;
        const auto instruction =
            [&](lang::MirBody &value,
                lang::MirInstructionId id) -> lang::MirInstruction & {
          for (auto &candidateBlock : value.blocks)
            for (auto &candidate : candidateBlock.instructions)
              if (candidate.id == id)
                return candidate;
          std::abort();
        };
        auto &original = writable(body);
        const auto *stage = &instruction(
            original, body.findValue(call.operands.front().value)->definition);
        if (stage->operands.size() != 1 ||
            stage->operands.front().kind != lang::MirOperandKind::Value)
          continue;
        const auto *copy = &instruction(
            original,
            body.findValue(stage->operands.front().value)->definition);
        while (copy->kind == lang::MirInstructionKind::Compute &&
               copy->operation == lang::MirOperation::Identity &&
               copy->operands.size() == 1 &&
               copy->operands.front().kind == lang::MirOperandKind::Value)
          copy = &instruction(
              original,
              body.findValue(copy->operands.front().value)->definition);
        if (copy->kind != lang::MirInstructionKind::Load ||
            copy->operands.size() != 1)
          continue;
        const auto *join = body.findPlace(copy->operands.front().place);
        const auto *result = body.findLoan(*call.loan);
        const auto *owner = result ? body.findPlace(result->source) : nullptr;
        if (!join || join->root != lang::MirPlaceRootKind::Temporary ||
            !owner || result->kind != lang::MirLoanKind::Stored)
          continue;
        const auto other = std::find_if(
            body.places.begin(), body.places.end(), [&](const auto &place) {
              return place.root == lang::MirPlaceRootKind::Binding &&
                     place.projections.empty() && place.type == owner->type &&
                     place.binding != owner->binding;
            });
        expect(other != body.places.end(),
               "#1280 has another same-typed owner");
        if (other == body.places.end())
          return;
        const auto rejects = [&](const auto &mutate, std::string_view message) {
          auto malformed = frontend.mir;
          auto &changed =
              writable(malformed.functionInstances()[function]).body;
          mutate(changed);
          expect(!gti_test::verifyMir(malformed).valid(), message);
        };
        rejects(
            [&](auto &changed) {
              changed.loans[result->id - 1].source = other->id;
            },
            "#1280 another same-typed owner cannot replace the joined owner");
        rejects(
            [&](auto &changed) {
              changed.loans[result->id - 1].source = join->id;
            },
            "#1280 the descriptor cannot replace its retained owner");
        rejects(
            [&](auto &changed) {
              changed.loans[result->id - 1].additionalDependencies.push_back(
                  {.source = other->id, .access = lang::AccessMode::ReadOnly});
            },
            "#1280 an unrelated extra owner is not the selected group set");
        rejects(
            [&](auto &changed) {
              changed.loans[result->id - 1].access = lang::AccessMode::Mutable;
            },
            "#1280 a joined text result cannot upgrade access");
        rejects(
            [&](auto &changed) {
              instruction(changed, stage->id).callInputIndex = 1;
            },
            "#1280 a joined supplier must have its exact input index");
        rejects(
            [&](auto &changed) {
              instruction(changed, stage->id).callSite = call.callSite + 1;
            },
            "#1280 a joined supplier must belong to this call");
        rejects(
            [&](auto &changed) {
              instruction(changed, call.id).borrowArgument = 1;
            },
            "#1280 a joined supplier cannot replace the declared origin");
        rejects(
            [&](auto &changed) {
              changed.places[join->id - 1].sourceValue = copy->hirValue + 1;
            },
            "#1280 a joined slot needs its exact materialization witness");
        rejects(
            [&](auto &changed) {
              instruction(changed, copy->id).operands.front().kind =
                  lang::MirOperandKind::Move;
            },
            "#1280 a joined supplier's load must copy its exact slot");
        rejects(
            [&](auto &changed) {
              instruction(changed, copy->id).operands.front().type =
                  lang::SemanticType::Int32;
            },
            "#1280 a joined supplier's copied operand must retain its exact "
            "type");
        rejects(
            [&](auto &changed) {
              auto &input = instruction(changed, stage->id);
              input.operands.front() = call.operands.front();
            },
            "#1280 a cyclic supplier cannot prove current contents");
        rejects(
            [&](auto &changed) {
              auto &changedCall = instruction(changed, call.id);
              changedCall.borrowOrigin = lang::BorrowOriginKind::None;
            },
            "#1280 a joined supplier needs the callee's declared return "
            "origin");
        rejects(
            [&](auto &changed) {
              const auto held = std::find_if(
                  changed.loans.begin(), changed.loans.end(),
                  [&](const auto &loan) {
                    return loan.id != result->id &&
                           loan.kind == lang::MirLoanKind::Stored &&
                           loan.source == owner->id;
                  });
              expect(held != changed.loans.end(),
                     "#1280 has the owner arm's stored group");
              if (held == changed.loans.end())
                return;
              lang::MirInstructionId fresh = 0;
              for (const auto &candidateBlock : changed.blocks)
                for (const auto &candidate : candidateBlock.instructions)
                  fresh = std::max(fresh, candidate.id);
              for (auto &candidateBlock : changed.blocks) {
                const auto read =
                    std::find_if(candidateBlock.instructions.begin(),
                                 candidateBlock.instructions.end(),
                                 [&](const auto &candidate) {
                                   return candidate.id == copy->id;
                                 });
                if (read != candidateBlock.instructions.end()) {
                  lang::MirInstruction end;
                  end.id = fresh + 1;
                  end.kind = lang::MirInstructionKind::EndBorrow;
                  end.loan = held->id;
                  candidateBlock.instructions.insert(read, std::move(end));
                  break;
                }
              }
            },
            "#1280 a group ended before the joined read is not available "
            "authority");
        for (bool additional : {false, true})
          rejects(
              [&](auto &changed) {
                const auto held = std::find_if(
                    changed.loans.begin(), changed.loans.end(),
                    [&](const auto &candidate) {
                      return candidate.id != result->id &&
                             candidate.kind == lang::MirLoanKind::Stored &&
                             candidate.source == owner->id;
                    });
                expect(held != changed.loans.end(),
                       "#1280 has its joined supplier's group");
                if (held == changed.loans.end())
                  return;
                if (additional)
                  held->additionalDependencies.push_back(
                      {.source = owner->id,
                       .access = lang::AccessMode::ReadOnly,
                       .conditions = {{}}});
                else
                  held->conditions.push_back({});
              },
              additional ? "#1280 a guarded additional dependency cannot use "
                           "the unguarded join proof"
                         : "#1280 a guarded primary dependency cannot use the "
                           "unguarded join proof");
        // Turn the owner arm into the existing literal arm, leaving the
        // claimed result owner intact. Known-empty is not a nonempty proof.
        rejects(
            [&](auto &changed) {
              const lang::MirInstruction *literal = nullptr;
              for (const auto &candidateBlock : changed.blocks)
                for (const auto &candidate : candidateBlock.instructions)
                  if (candidate.destination == join->id &&
                      candidate.operands.size() == 1 &&
                      candidate.operands.front().kind ==
                          lang::MirOperandKind::Value) {
                    const auto *value =
                        changed.findValue(candidate.operands.front().value);
                    if (value &&
                        instruction(changed, value->definition).operation ==
                            lang::MirOperation::Literal)
                      literal = &candidate;
                  }
              expect(literal != nullptr, "#1280 has an ownerless literal arm");
              if (literal)
                for (auto &candidateBlock : changed.blocks)
                  for (auto &candidate : candidateBlock.instructions)
                    if (candidate.destination == join->id &&
                        candidate.id != literal->id)
                      candidate.operands = literal->operands;
            },
            "#1280 known-empty joined contents cannot certify a retained "
            "owner");
        return;
      }
  }
  expect(false, "#1280 fixture has an exact joined text producer");
}

// A join with two owners keeps both; the single-owner extension must not
// introduce a way to drop or redirect an alternative's dependency.
void checkJoinedTextAlternativeOwners() {
  const auto frontend =
      analyzeEarlierRecords("joined-text-alternatives.gti", R"(
import std.string;
int inspect(std::string_view& value) { return int(value.size()); }
int selected(bool choose) {
  std::string a{"hello"};
  std::string b{"world"};
  return inspect((choose ? a.view() : b.view()).substr(0, 2));
}
int main() { return selected(true) + selected(false) - 4; }
)");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "#1280 two-owner joined control verifies");
  if (!frontend.canGenerateCode())
    return;
  for (std::size_t index = 0; index < frontend.mir.functionInstances().size();
       ++index) {
    const auto &body = frontend.mir.functionInstances()[index].body;
    for (const auto &loan : body.loans) {
      if (loan.entry || loan.kind != lang::MirLoanKind::Stored ||
          loan.additionalDependencies.size() != 1)
        continue;
      auto malformed = frontend.mir;
      auto &changed = writable(malformed.functionInstances()[index]).body;
      changed.loans[loan.id - 1].additionalDependencies.clear();
      expect(!gti_test::verifyMir(malformed).valid(),
             "#1280 a joined result cannot omit its secondary owner");
      changed.loans[loan.id - 1] = loan;
      changed.loans[loan.id - 1].additionalDependencies.front().source =
          loan.source;
      expect(
          !gti_test::verifyMir(malformed).valid(),
          "#1280 duplicating the primary owner cannot stand for the secondary");
      changed.loans[loan.id - 1] = loan;
      const auto secondary =
          std::find_if(changed.loans.begin(), changed.loans.end(),
                       [&](const auto &candidate) {
                         return candidate.id != loan.id &&
                                candidate.kind == lang::MirLoanKind::Stored &&
                                candidate.source ==
                                    loan.additionalDependencies.front().source;
                       });
      expect(secondary != changed.loans.end(),
             "#1280 has its second owner's group");
      if (secondary != changed.loans.end()) {
        lang::MirInstructionId fresh = 0;
        for (const auto &block : changed.blocks)
          for (const auto &instruction : block.instructions)
            fresh = std::max(fresh, instruction.id);
        for (auto &block : changed.blocks) {
          const auto call = std::find_if(
              block.instructions.begin(), block.instructions.end(),
              [&](const auto &instruction) {
                return instruction.kind == lang::MirInstructionKind::Call &&
                       instruction.loan == loan.id;
              });
          if (call != block.instructions.end()) {
            lang::MirInstruction end;
            end.id = fresh + 1;
            end.kind = lang::MirInstructionKind::EndBorrow;
            end.loan = secondary->id;
            block.instructions.insert(call, std::move(end));
            break;
          }
        }
        expect(!gti_test::verifyMir(malformed).valid(),
               "#1280 a secondary supplier ended before invocation cannot be "
               "retained");
      }
      return;
    }
  }
  expect(false, "#1280 two-owner control has a secondary dependency");
}

// A lambda's borrowing capture of a text view is a reference to the enclosing
// body's view, as a reference formal is to its caller's: its shell loan keeps
// that capture's own abstract text entry, never another capture's.
void checkBorrowCaptureTextEntries() {
  const auto frontend = analyzeEarlierRecords(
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
             gti_test::verifyMir(frontend.mir).valid(),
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
      return !gti_test::verifyMir(malformed).valid();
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
  const auto frontend = analyzeEarlierRecords(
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
             gti_test::verifyMir(frontend.mir).valid(),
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
        expect(!gti_test::verifyMir(malformed).valid(),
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
  const auto frontend = analyzeEarlierRecords(
      "capture-shell-owners.gti",
      "import std.string;\n"
      "int main() {\n"
      "  std::string owner{\"dynamic\"};\n"
      "  std::string_view view = owner.view();\n"
      "  auto size = [&view]() -> std::size_t { return view.size(); };\n"
      "  return size() == 7 ? 0 : 1;\n"
      "}\n");
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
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
        return !gti_test::verifyMir(malformed).valid();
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
  const auto frontend = analyzeEarlierRecords("named-enum-payload.gti", R"(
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
             gti_test::verifyMir(frontend.mir).valid(),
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
    expect(!gti_test::verifyMir(malformed).valid(), message);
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
  const auto frontend = analyzeEarlierRecords(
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
             gti_test::verifyMir(frontend.mir).valid(),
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
          return !gti_test::verifyMir(malformed).valid();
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
             gti_test::verifyMir(frontend.mir).valid(),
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
            !gti_test::verifyMir(malformed).valid(),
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
             gti_test::verifyMir(frontend.mir).valid(),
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
  const auto baselineVerification = gti_test::verifyMir(baseline);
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
    const auto result = gti_test::verifyMir(malformed);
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

// The shape of an instruction, a place and a type is no question of lifetimes.
// Each wrong shape is refused whichever checker judges the program's loans.
void checkShapesUnderBothBorrowCheckers(bool lifetimes) {
  const auto library =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  lang::FrontendOptions options;
  options.borrowCheck.enforce = lifetimes;
  const auto frontend =
      lang::Frontend(options).analyze("shapes.gti", R"(
import std.string;
import std.utility;
class Big {
public:
  int a = 1;
  mut std::string name{"n"};
  Big() = default;
};
int&<a> larger<lifetime a>(int&<a> x, int&<a> y) {
  if (x > y) { return x; }
  return y;
}
int main() {
  int x = 40;
  mut Big big{};
  double y = 2.5;
  int z = x;
  bool ok = y > 2.0;
  int field = big.a;
  std::string taken = std::move(big.name);
  int most = larger(x, z);
  [[discard]] larger(x, z);
  return ok && taken.size() == 1 ? most - 40 + field - 1 : 1;
}
)",
                                      {library / "prelude.gti"}, {}, {library});
  const std::string mode = lifetimes ? " (lifetimes)" : " (earlier checker)";
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode() &&
             gti_test::verifyMir(frontend.mir).valid(),
         "shape baseline verifies" + mode);
  if (!frontend.canGenerateCode())
    return;

  // Applies `change` at every place of the program where it can, one at a
  // time. It returns whether it changed the body.
  const auto refused = [&](const std::string &what, auto change,
                           std::string_view reason = {}) {
    std::size_t sites = 0;
    for (std::size_t f = 0; f < frontend.mir.functionInstances().size(); ++f) {
      const auto *source = frontend.hir.findFunctionInstance(
          frontend.mir.functionInstances()[f].id);
      if (source == nullptr ||
          source->sourceUnit != frontend.sourceGraph.entryUnit())
        continue;
      for (std::size_t at = 0;; ++at) {
        auto malformed = frontend.mir;
        auto &body = writable(malformed.functionInstances()[f]).body;
        std::size_t left = at;
        if (!change(malformed, body, left))
          break;
        ++sites;
        expect(lang::rebuildMirValueUses(body), what + " keeps its values");
        const auto result = gti_test::verifyMir(malformed);
        expect(!result.valid(), what + " is refused" + mode);
        expect(reason.empty() || (!result.valid() &&
                                  result.errors.front().message.find(reason) !=
                                      std::string::npos),
               what + " is refused for its own reason" + mode + ": " +
                   (result.valid() ? "" : result.errors.front().message));
      }
    }
    expect(sites != 0, what + " has a site" + mode);
  };
  const auto eachInstruction = [](lang::MirBody &body, std::size_t &left,
                                  auto edit) {
    for (auto &block : body.blocks)
      for (auto &instruction : block.instructions)
        if (edit(instruction, left))
          return true;
    return false;
  };
  const auto withoutProjections = [&](lang::MirOperandKind operand) {
    return [&, operand](const lang::MirProgram &, lang::MirBody &body,
                        std::size_t &left) {
      return eachInstruction(body, left, [&](auto &instruction, auto &rest) {
        for (const auto &source : instruction.operands)
          for (auto &place : body.places)
            if (source.kind == operand && place.id == source.place &&
                place.root == lang::MirPlaceRootKind::Binding &&
                !place.projections.empty() && rest-- == 0) {
              place.projections.clear();
              place.key.reset();
              return true;
            }
        return false;
      });
    };
  };
  refused("a copy that lost its projections",
          withoutProjections(lang::MirOperandKind::Copy));
  refused("a move that lost its projections",
          withoutProjections(lang::MirOperandKind::Move));
  refused("a binding with another type",
          [](const lang::MirProgram &, lang::MirBody &body, std::size_t &left) {
            for (auto &place : body.places)
              if (place.root == lang::MirPlaceRootKind::Binding &&
                  place.projections.empty() &&
                  place.type != lang::SemanticType(lang::SemanticType::Int32) &&
                  left-- == 0) {
                place.type = lang::SemanticType::Int32;
                return true;
              }
            return false;
          });
  refused(
      "an Initialize with a value of another type",
      [&](const lang::MirProgram &, lang::MirBody &body, std::size_t &left) {
        std::vector<lang::MirOperand> values;
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions)
            if (instruction.kind == lang::MirInstructionKind::Initialize &&
                instruction.operands.size() == 1 &&
                instruction.operands[0].kind == lang::MirOperandKind::Value)
              values.push_back(instruction.operands[0]);
        return eachInstruction(body, left, [&](auto &instruction, auto &rest) {
          if (instruction.kind != lang::MirInstructionKind::Initialize ||
              instruction.operands.size() != 1 ||
              instruction.operands[0].kind != lang::MirOperandKind::Value)
            return false;
          const auto *target = body.findPlace(*instruction.destination);
          for (const auto &value : values)
            if (!lang::isInitializationType(target->type, value.type) &&
                rest-- == 0) {
              instruction.operands[0] = value;
              return true;
            }
          return false;
        });
      });
  // Without the loan, code generation took the address for the value. All of
  // the loan goes, as if lowering had never made it.
  refused(
      "a call that returns a reference without its loan",
      [&](const lang::MirProgram &, lang::MirBody &body, std::size_t &left) {
        if (body.loans.empty() || left != 0)
          return false;
        const auto last = body.loans.back().id;
        bool found = false;
        for (auto &block : body.blocks) {
          for (auto &instruction : block.instructions)
            if (instruction.kind == lang::MirInstructionKind::Call &&
                instruction.result && instruction.loan == last) {
              instruction.loan.reset();
              found = true;
            }
          if (found)
            std::erase_if(block.instructions, [&](const auto &instruction) {
              return instruction.kind == lang::MirInstructionKind::EndBorrow &&
                     instruction.loan == last;
            });
        }
        if (found)
          body.loans.pop_back();
        return found;
      },
      lifetimes ? "a call returns a reference without its loan" : "");
}

} // namespace

int main() {
  checkShapesUnderBothBorrowCheckers(false);
  checkShapesUnderBothBorrowCheckers(true);
  checkOwnerlessTextTemporaryArguments();
  checkByValueStoredFieldAliasReturn();
  checkStoredCarrierReferenceReturns();
  checkNamedEnumPayloadOrigins();
  checkTextReferenceOwners();
  checkJoinedTextSupplierOwners();
  checkJoinedTextAlternativeOwners();
  checkBorrowedShellCaptureOwners();
  checkBorrowCaptureTextEntries();
  checkProvenanceOnlyCarrierOwners();
  checkTemporaryTextArgumentDependencies();
  checkConstructorFieldCopies();
  checkFreshFactoryPayloadAncestry();
  checkNamedCarrierPayloadAncestry();
  checkOverwrittenTextStoreIsNotBlamed();
  // A static method maps its result field by field, a free function does not.
  checkResultInObjectWithSeveralReferences("own_of");
  checkResultInObjectWithSeveralReferences("Two::of");
  checkMixedEnumResultContracts();
  checkConstructorFieldStages();
  checkPlaceProjectionTypes();
  checkIntegerLiteralRange();
  checkSpecialMemberPolicy();
  if (failures != 0)
    return 1;
  std::cout << "MIR verifier hardening tests passed\n";
}
