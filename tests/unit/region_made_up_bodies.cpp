// Guards of the borrow check (RFC 0021) for what the compiler does not make
// today: each case changes a real program, and the check has to notice.
#include "../../src/compiler/regions/globals.h"
#include "../../src/compiler/regions/override.h"
#include "../../src/compiler/regions/written.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/mir_effects.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>

namespace {
using namespace lang;
using namespace lang::regions;

using Inspect = std::function<int(RegionSchemeProvider &, const HirProgram &,
                                  const MirProgram &)>;

// The number of failures of `inspect`, or one if nothing was lowered.
// `overlooked` are the errors of other rules, which refuse the program first.
// `threads` follows what std/thread.gti says.
int inspect(const std::string &source, const Inspect &inspect,
            std::string_view overlooked = {}, std::string_view threads = {}) {
  FrontendOptions options;
  int failures = 1;
  if (!overlooked.empty())
    options.overlook = [overlooked](const Diagnostic &error) {
      return overlooked.contains(error.code);
    };
  if (source.contains("import std.thread;")) {
    options.target = TargetInfo::host();
    options.target.executionProfile = ExecutionProfile::Concurrent;
    options.target.runtimeCapabilities.threads = true;
  }
  options.inspectionOnly = true;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    failures = inspect(schemes, hir, mir);
  };
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  std::unordered_map<std::string, std::string> overlay;
  if (!threads.empty()) {
    const auto path = library / "std/thread.gti";
    std::ifstream input(path);
    std::string text{std::istreambuf_iterator<char>(input), {}};
    overlay.emplace(std::filesystem::weakly_canonical(path).string(),
                    text.append(threads));
  }
  const auto result = Frontend(options).analyze(
      "made-up.gti", source, {library / "prelude.gti"}, overlay, {library});
  for (const Diagnostic &diagnostic : result.diagnostics)
    std::cerr << diagnostic.code << ' ' << diagnostic.message << '\n';
  return failures;
}

const HirFunctionInstance *function(const HirProgram &hir,
                                    std::string_view name) {
  for (const HirFunctionInstance &one : hir.functionInstances())
    if (one.source && one.source->name().lexeme == name)
      return &one;
  return nullptr;
}

// Whether a body of this kind has a reason with this text.
bool unproven(const RegionCheckReport &report, MirBodyKind kind,
              std::string_view text) {
  return std::ranges::any_of(report.bodies, [&](const RegionBodyReport &body) {
    return body.address.kind == kind &&
           std::ranges::any_of(body.unsupported, [&](const auto &reason) {
             return reason.first.contains(text);
           });
  });
}

// Whether the function with this name has an error with this text.
bool refused(const RegionCheckReport &report, std::string_view name,
             std::string_view text) {
  return std::ranges::any_of(report.bodies, [&](const RegionBodyReport &body) {
    return body.name == name &&
           std::ranges::any_of(body.errors, [&](const auto &error) {
             return error.message.contains(text);
           });
  });
}

MirBody &bodyOf(MirProgram &mir, const HirFunctionInstance &function) {
  return const_cast<MirBody &>(
      *findMirBody(mir, {MirBodyKind::Function, function.id}));
}

int expect(bool value, std::string_view what) {
  if (!value)
    std::cerr << what << '\n';
  return value ? 0 : 1;
}
} // namespace

// A borrowed temporary needs an end, or nothing would stop its last use.
GTI_UNIT_TEST(region_made_up_temporary_without_an_end) {
  constexpr std::string_view reason = "a temporary whose end is not known";
  return inspect(
      R"(int two() { return 2; }
int read(int& x) { return x; }
int main() { return read(two()) - 2; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        MirProgram changed = mir;
        const auto *main = function(hir, "main");
        if (!main)
          return 1;
        for (const MirFunctionInstance &one : changed.functionInstances())
          if (one.id == main->id)
            for (MirBlock &block : const_cast<MirBody &>(one.body).blocks)
              for (MirInstruction &instruction : block.instructions)
                instruction.fullExpressionEnd = 0;
        return expect(!unproven(checkRegions(hir, mir, schemes),
                                MirBodyKind::Function, reason),
                      "the real program has no end") +
               expect(unproven(checkRegions(hir, changed, schemes),
                               MirBodyKind::Function, reason),
                      "a missing end was not noticed");
      });
}

// An initializer that uses a value which its body does not have is not known as
// a whole. What it writes is not judged then.
GTI_UNIT_TEST(region_made_up_initializer_with_a_missing_value) {
  constexpr std::string_view reason = "a lifetime written in the body";
  return inspect(
      R"(class View<lifetime a> { public: int&<a> n; View(int&<a> n) : n(n) {} };
int number = 2;
int kept = View<static>(number).n;
int main() { return kept - 2; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        int failures = expect(!unproven(checkRegions(hir, mir, schemes),
                                        MirBodyKind::Module, reason),
                              "the real initializer is not judged");
        auto &values = const_cast<std::vector<HirValue> &>(hir.module().values);
        for (HirValue &value : values)
          value.sequencedInputs.push_back(values.size() + 100);
        return failures + expect(unproven(checkRegions(hir, mir, schemes),
                                          MirBodyKind::Module, reason),
                                 "a missing value was not noticed");
      });
}

// Destroying an owner of an unknown class runs nobody knows what.
GTI_UNIT_TEST(region_made_up_class_without_a_cleanup) {
  return inspect(
      R"(import std.memory;
interface Base { int id(); };
class Derived : public Base {
public:
  Derived() {}
  ~Derived() {}
  int id() override { return 2; }
};
int main() {
  std::unique_ptr<Base> one =
      std::upcast_unique<Base, Derived>(std::make_unique<Derived>());
  return one->id() - 2;
}
)",
      [&](RegionSchemeProvider &, const HirProgram &hir,
          const MirProgram &mir) {
        const auto named = [&](const MirProgram &program,
                               std::string_view name) {
          return std::ranges::find_if(
              program.classInstances(), [&](const auto &one) {
                const auto &type = hir.classInstances()[one.id - 1];
                return type.source && type.source->name().lexeme == name;
              });
        };
        MirProgram changed = mir;
        const auto base = named(mir, "Base");
        const auto derived = named(changed, "Derived");
        if (base == mir.classInstances().end() ||
            derived == changed.classInstances().end())
          return expect(false, "no classes");
        const auto owner =
            mirUniqueCleanupType(mir, SemanticType::uniqueOwnerOf(base->type));
        if (!owner)
          return expect(false, "no cleanup of the owner");
        // An owner of nothing that its type names.
        const_cast<MirClassInstance &>(*derived).compilerCapability =
            CompilerCapabilityTypeKind::SharedOwner;
        return expect(ClosedCalls(hir, mir).destructors(*owner) != std::nullopt,
                      "the real destructors are not known") +
               expect(!ClosedCalls(hir, changed).destructors(*owner),
                      "a missing cleanup was not noticed");
      });
}

// A closure that no body makes has to be in the initializer of a `thread_local`
// or it has no text to search.
GTI_UNIT_TEST(region_made_up_closure_without_a_maker) {
  constexpr std::string_view reason = "a closure without the body around it";
  return inspect(
      R"(int main() {
  auto two = [](int x) -> int { return x + 1; };
  return two(1) - 2;
}
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        MirProgram changed = mir;
        for (const MirFunctionInstance &one : changed.functionInstances())
          for (MirBlock &block : const_cast<MirBody &>(one.body).blocks)
            for (MirInstruction &instruction : block.instructions)
              instruction.lambdaTarget.reset();
        return expect(!unproven(checkRegions(hir, mir, schemes),
                                MirBodyKind::Lambda, reason),
                      "the real closure has no body around it") +
               expect(unproven(checkRegions(hir, changed, schemes),
                               MirBodyKind::Lambda, reason),
                      "a closure without a maker was not noticed");
      });
}

// The name of a static member can be that of something harmless. The class
// before the `::` has lifetimes all the same.
GTI_UNIT_TEST(region_made_up_member_of_a_class_with_lifetimes) {
  return inspect(
      R"(class many { public: many() {} };
class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
  static int many() { return 2; }
};
class Plain { public: Plain() {} static int many() { return 2; } };
int shown() { return View::many(); }
int plain() { return Plain::many(); }
int main() { return shown() - plain(); }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *shown = function(hir, "shown");
        const auto *plain = function(hir, "plain");
        if (!shown || !plain)
          return expect(false, "no functions");
        const WrittenTypes types(schemes.declarations(), hir, mir.target());
        // Nothing is known to be harmless in advance.
        const auto reason =
            types.reason(shown->source, nullptr, shown->body, {});
        const auto none = types.reason(plain->source, nullptr, plain->body, {});
        return expect(reason && reason->contains("a member of View"),
                      reason.value_or("a member was not noticed")) +
               expect(!none, none.value_or(""));
      });
}

// Only a variable or a field that is called has a name that is no type.
GTI_UNIT_TEST(region_made_up_called_value) {
  return inspect(
      R"(import std.functional;
class Twice<std::copy_constructible F> {
  F call;
public:
  Twice(F call) : call(call) {}
  int again(int x) { return call(call(x)); }
};
int run<std::copy_constructible F>(F call) { Twice<F> two{call}; return two.again(1); }
int main() { return run([](int x) -> int { return x + 1; }) - 3; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &) {
        const auto *run = function(hir, "again");
        if (!run)
          return expect(false, "no function");
        // How many of the called names are known to be no type.
        const auto known = [&](const HirBody &body) {
          const auto writes =
              findWrites(body, {SchemeOwner::Kind::Function, run->declaration},
                         hir, schemes);
          int count = 0;
          for (const HirValue &value : body.values)
            if (const auto *call = exprAs<Call>(value.source))
              count += writes.judged.contains(call->callee().get());
          return count;
        };
        HirBody changed = run->body;
        for (HirValue &value : changed.values)
          if (value.kind == HirValueKind::Variable ||
              value.kind == HirValueKind::MemberAccess)
            value.info.category = ValueCategory::Value;
        std::cerr << known(run->body) << " and " << known(changed)
                  << " names\n";
        return expect(known(run->body) == 2,
                      "a called field is taken for a type") +
               expect(known(changed) == 0,
                      "a called value that is no place is taken for a field");
      });
}

// Each `_` beside a written lifetime is one of its own. Two globals must not
// get one between them.
GTI_UNIT_TEST(region_made_up_lifetimes_of_two_initializers) {
  // The lifetimes in the constraints of the module with this many globals.
  const auto regions = [](int globals) {
    std::string source = R"(int number = 2;
class Two<lifetime a, lifetime b> {
public:
  int&<a> m;
  int&<b> n;
  Two(int&<a> m, int&<b> n) : m(m), n(n) {}
};
)";
    for (int i = 0; i < globals; ++i)
      source += "int kept" + std::to_string(i) +
                " = Two<_, static>(number, number).m;\n";
    source += "int main() { return 0; }\n";
    int count = 0;
    inspect(source, [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                        const MirProgram &mir) {
      for (const RegionBodyReport &body :
           checkRegions(hir, mir, schemes).bodies)
        if (body.address.kind == MirBodyKind::Module &&
            body.verdict == RegionVerdict::Accepted)
          count = static_cast<int>(body.regions);
      return 0;
    });
    return count;
  };
  const int none = regions(0), one = regions(1), two = regions(2);
  std::cerr << none << ' ' << one << ' ' << two << " lifetimes\n";
  return expect(one > none && two - one == one - none,
                "the second global shares a lifetime with the first");
}

// An update in place is a read and a write.
// Changed: the kind of one instruction, `Assign` to `Modify`.
// No program was found. `emitModify` (mir_body_lowering.cpp:19384) can make
// one, but makes a load, a sum and an assignment wherever
// `orderedCompoundSchedule` (:19054) has an answer. It had one for `++` and
// `--` of every kind of place that was tried.
GTI_UNIT_TEST(region_made_up_update_in_place) {
  return inspect(
      R"(int borrowed(mut int x) { int& seen = x; x = 2; return seen; }
int free(mut int x) { int& seen = x; int n = seen; x = 2; return n; }
int main() { return borrowed(1) + free(1) - 3; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        MirProgram changed = mir;
        int updates = 0;
        for (const char *name : {"borrowed", "free"}) {
          const auto *one = function(hir, name);
          if (!one)
            return expect(false, "no function");
          for (MirBlock &block : bodyOf(changed, *one).blocks)
            for (MirInstruction &each : block.instructions)
              if (each.kind == MirInstructionKind::Assign) {
                each.kind = MirInstructionKind::Modify;
                each.operands.clear();
                ++updates;
              }
        }
        const auto report = checkRegions(hir, changed, schemes);
        return expect(updates == 2, "no assignments to change") +
               expect(refused(report, "borrowed", "conflicts with a borrow"),
                      "a borrowed variable may be updated") +
               expect(!refused(report, "free", ""),
                      "a variable may not be updated after its borrow");
      },
      "GTI-S2017 GTI-S2045 GTI-S2127");
}

// Every thread has a task that the program names. Without the name, nobody
// would ask what the task holds.
// Changed: the instruction that the only `MirThreadTaskAdapter` names.
// No program gets there: the lowering makes an adapter for each task and looks
// for its instruction (mir_lowering.cpp:1193), and the MIR verifier refuses an
// adapter without one (mir_program_verifier.cpp:27373).
GTI_UNIT_TEST(region_made_up_thread_without_a_task) {
  constexpr std::string_view reason = "a task without its value";
  return inspect(
      R"(import std.thread;
int main() {
  auto thread = std::thread::start([]() -> void { int n = 1; });
  return 0;
}
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        MirProgram changed = mir;
        int adapters = 0;
        for (const MirThreadTaskAdapter &one : changed.threadTaskAdapters()) {
          const_cast<MirThreadTaskAdapter &>(one).spawnInstruction = 0;
          ++adapters;
        }
        return expect(adapters == 1, "no task to change") +
               expect(!unproven(checkRegions(hir, mir, schemes),
                                MirBodyKind::Function, reason),
                      "the real thread has no task") +
               expect(unproven(checkRegions(hir, changed, schemes),
                               MirBodyKind::Function, reason),
                      "a thread without a task was not noticed");
      });
}

// GTI-S2084 refuses every task with a borrow. The check has its own rule for
// what a thread takes along, and does not count on that one.
GTI_UNIT_TEST(region_made_up_thread_with_a_borrow) {
  return inspect(
      R"(import std.thread;
int leaves() {
  int value = 3;
  auto thread = std::thread::start([&value]() -> void { int seen = value; });
  return 0;
}
int stays() {
  int value = 3;
  auto thread = std::thread::start([value]() -> void { int seen = value; });
  return 0;
}
int main() { return leaves() + stays(); }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto report = checkRegions(hir, mir, schemes);
        return expect(refused(report, "leaves", "conflicts with a borrow"),
                      "a thread may borrow a local") +
               expect(!refused(report, "stays", ""),
                      "a thread may not have a copy");
      },
      "GTI-S2084");
}

// The same for what a task returns. Here it lends a part of the task, which
// ends in the other thread.
GTI_UNIT_TEST(region_made_up_thread_that_lends_its_task) {
  return inspect(
      R"(import std.thread;
int main() { return std::lent() + std::owned(); }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto report = checkRegions(hir, mir, schemes);
        return expect(refused(report, "lent", "conflicts with a borrow"),
                      "a thread may lend its task") +
               expect(!refused(report, "owned", ""),
                      "a thread may not return a number");
      },
      "GTI-S2084", R"(
export namespace std {
class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
};
class Lends {
  int n = 4;
public:
  Lends() {}
  View<_> operator()() { return View<_>(this.n); }
};
class Counts {
  int n = 4;
public:
  Counts() {}
  int operator()() { return this.n; }
};
int lent() {
  mut int32_t status = 0;
  {
    mut gti_internal::thread_result_handle<View<_>> handle =
        gti_internal::thread_result_handle_empty<View<_>>();
    status = gti_internal::thread_result_spawn(handle, Lends());
  }
  return int(status);
}
int owned() {
  mut int32_t status = 0;
  {
    mut gti_internal::thread_result_handle<int> handle =
        gti_internal::thread_result_handle_empty<int>();
    status = gti_internal::thread_result_spawn(handle, Counts());
  }
  return int(status);
}
}
)");
}

// If a function lends a global, nobody may take it for one whose effects are
// all known.
// Changed: the `outputs` of one row of `programGlobalEffects`.
// No program gets there: only the reader of a compiled library fills `outputs`
// (region_global_effects.cpp:222), and region_check_linked.cpp:824 takes no
// such row.
GTI_UNIT_TEST(region_made_up_body_that_lends_a_global) {
  return inspect(
      R"(int one() { return 1; }
int two() { return one(); }
int main() { return two() - 1; }
)",
      [&](RegionSchemeProvider &, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *one = function(hir, "one");
        const auto *two = function(hir, "two");
        if (!one || !two)
          return 1;
        const CalleeKey lender{MirBodyKind::Function, one->id};
        const CalleeKey caller{MirBodyKind::Function, two->id};
        GlobalEffectsTable local{{lender, {.known = true}},
                                 {caller, {.known = true}}};
        const auto plain = programGlobalEffects(hir, mir, local);
        local[lender].outputs = {
            {RegionGlobalOutput::Kind::Result, 0, {"global", {}}}};
        const auto lending = programGlobalEffects(hir, mir, local);
        return expect(plain.at(lender).known && plain.at(caller).known,
                      "the real functions are not known") +
               expect(!lending.at(lender).known && !lending.at(caller).known,
                      "a function that lends a global counts as known");
      });
}

// Only the condition of an `if constexpr` and of a `static_assert` is
// answered by the compiler. A member of a class with lifetimes that is named
// in another one stays in question.
// The case asks `WrittenTypes::reason` directly, and says that nothing is
// judged. The checker says what it has judged (regions/check.cpp:3201). No
// program was found in which that leaves out a member that runs.
GTI_UNIT_TEST(region_made_up_member_in_a_condition) {
  return inspect(
      R"(class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
  static constexpr int many() { return 2; }
};
int runs() { if (View::many() == 2) { return 1; } return 0; }
int answered() { if constexpr (View::many() == 2) { return 1; } return 0; }
int asserted() { static_assert(View::many() == 2, "two"); return 1; }
int main() { return runs() + answered() + asserted() - 3; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const WrittenTypes types(schemes.declarations(), hir, mir.target());
        int failures = 0;
        for (const auto &[name, noted] : {std::pair{"runs", true},
                                          {"answered", false},
                                          {"asserted", false}}) {
          const auto *one = function(hir, name);
          if (!one)
            return expect(false, "no function");
          // Nothing is known to be harmless in advance.
          const auto reason = types.reason(one->source, nullptr, one->body, {});
          failures += expect(
              noted == (reason && reason->contains("a member of View")), name);
        }
        return failures;
      });
}

// A variable in a default argument is written with the names around the
// function that has the default, not with those around the call.
// Changed: the variable that one binding of `run` belongs to.
// No program was found. Only a macro puts a variable into a default argument,
// and none of eight could name a lifetime, a type parameter or an alias of the
// class around it (GTI-S2000).
GTI_UNIT_TEST(region_made_up_variable_of_a_default_argument) {
  return inspect(
      R"(class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
  int read() { return this.n; }
};
int number = 2;
#macro int look() {
  View view{number};
  return view.read();
}
class Taker {
public:
  using Kept = View<static>;
  Taker() {}
  int take(int seen = look!()) {
    Kept own{number};
    return own.read() + seen;
  }
};
class Runner<lifetime a> {
public:
  using Kept = View<a>;
  int&<a> n;
  Runner(int&<a> n) : n(n) {}
  int run() { return Taker().take() + this.n; }
};
int main() { return Runner(number).run() - 6; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &) {
        const auto *run = function(hir, "run");
        const auto *take = function(hir, "take");
        if (!run || !take)
          return expect(false, "no methods");
        const auto local = [](const HirBody &body,
                              std::string_view name) -> const VariableDecl * {
          for (const HirBinding &binding : body.bindings)
            if (binding.variable && binding.variable->name().lexeme == name)
              return binding.variable;
          return nullptr;
        };
        const auto *view = local(run->body, "view");
        const auto *own = local(take->body, "own");
        if (!view || !own)
          return expect(false, "no variables");
        // A macro cannot name `Kept`. Here the variable is one that does.
        HirBody changed = run->body;
        for (HirBinding &binding : changed.bindings)
          if (binding.variable == view)
            binding.variable = own;
        const SchemeOwner owner{SchemeOwner::Kind::Function, run->declaration};
        const auto writes = findWrites(changed, owner, hir, schemes);
        return expect(writes.locals.contains(own),
                      "the `static` of a default argument is lost");
      });
}

// What an override needs of its caller can be asked for only where the
// signature of its base leaves the lifetimes open.
// The case asks `dispatchNeeds` directly for relations that `pick` does not
// need. No program was found: `compareOverride` refuses an override that needs
// more than its base says, and no program that was tried got further.
GTI_UNIT_TEST(region_made_up_need_of_an_override) {
  return inspect(
      R"(class Base {
public:
  Base() {}
  virtual int&<a> pick<lifetime a>(int&<a> named, int& open) { return named; }
};
class Derived : public Base {
public:
  Derived() : Base() {}
  int&<a> pick<lifetime a>(int&<a> named, int& open) override { return named; }
};
int main() {
  int x = 1;
  int y = 2;
  Derived object{};
  return object.pick(x, y) - 1;
}
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        TypeTable types(mir, schemes);
        int seen = 0;
        int failures = 0;
        for (const HirFunctionInstance &one : hir.functionInstances()) {
          const auto *method = mir.findFunctionInstance(one.id);
          if (!one.source || one.source->name().lexeme != "pick" || !method)
            continue;
          // `a` has number 0, the receiver 1 and `open` 2.
          const auto asked = [&](std::size_t longer, std::size_t shorter) {
            return dispatchNeeds(mir, types, *method, {{longer, shorter}});
          };
          const auto open = asked(2, staticSlotPosition);
          if (!open || open->empty())
            continue; // The base overrides nothing.
          ++seen;
          failures += expect(!asked(0, staticSlotPosition),
                             "a written lifetime can be `static`");
          failures += expect(!asked(2, 0), "a written lifetime can be shorter");
          failures += expect(asked(0, 2).has_value(),
                             "an open lifetime cannot be shorter");
        }
        return failures + expect(seen == 1, "no override");
      });
}
