// Guards of the borrow check (RFC 0021) for what the compiler does not make
// today: each case changes a real program, and the check has to notice.
#include "../../src/compiler/mir_invocation_queries.h"
#include "../../src/compiler/regions/globals.h"
#include "../../src/compiler/regions/override.h"
#include "../../src/compiler/regions/written.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/mir_effects.h"
#include "gti/mir_verification_cache.h"
#include "gti/region_check.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace {
using namespace lang;
using namespace lang::regions;

using Inspect = std::function<int(RegionSchemeProvider &, const HirProgram &,
                                  const MirProgram &)>;

// The number of failures of `inspect`, or one if nothing was lowered.
// `overlooked` are the errors of other rules, which refuse the program first.
// `added` follows what a file of the library says.
int inspect(const std::string &source, const Inspect &inspect,
            std::string_view overlooked = {}, std::string_view added = {},
            const char *file = "std/thread.gti",
            const std::filesystem::path &program = "made-up.gti",
            bool enforce = false) {
  FrontendOptions options;
  options.borrowCheck.enforce |= enforce;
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
  if (!added.empty()) {
    const auto path = library / file;
    std::ifstream input(path);
    std::string text{std::istreambuf_iterator<char>(input), {}};
    overlay.emplace(std::filesystem::weakly_canonical(path).string(),
                    text.append(added));
  }
  const auto result = Frontend(options).analyze(
      program, source, {library / "prelude.gti"}, overlay, {library});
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
        const WrittenTypes types({schemes.declarations(), hir, mir.target()});
        // Nothing is known to be harmless in advance.
        const auto reason =
            types.reason(shown->source, nullptr, shown->body, {});
        const auto none = types.reason(plain->source, nullptr, plain->body, {});
        return expect(reason && reason->contains("a member of View"),
                      reason.value_or("a member was not noticed")) +
               expect(!none, none.value_or(""));
      });
}

// A constant gets the table of written types of the one before it only if that
// was made from the same declarations, variables and target. No program has a
// macro that declares something between two constants: GTI does not allow
// declarations there. So the case adds one to the list itself.
GTI_UNIT_TEST(region_written_types_are_kept) {
  return inspect(
      R"(class Fixed<uint64_t n> { public: uint64_t size = n; Fixed() = default; };
constexpr uint64_t limit = 2;
using One = Fixed<1>;
int counts() { One one{}; return int(one.size); }
uint64_t sizes() { Fixed<limit> two{}; return two.size; }
int main() { return counts() + int(sizes()) - 3; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *counts = function(hir, "counts");
        const auto *sizes = function(hir, "sizes");
        if (!counts || !sizes)
          return expect(false, "no functions");
        const auto known = [&](const WrittenTypes &types, const auto *body) {
          return !types.reason(body->source, nullptr, body->body, {});
        };
        const WrittenTypes::Inputs all(schemes.declarations(), hir,
                                       mir.target());
        std::shared_ptr<const WrittenTypes> kept;
        // The alias comes between two constants.
        WrittenTypes::Inputs before = all;
        std::erase_if(before.declarations, [](const Stmt *declaration) {
          const auto *const alias = stmtAs<TypeAliasDecl>(declaration);
          return alias && alias->name().lexeme == "One";
        });
        const auto without = WrittenTypes::find(before, &kept);
        int failures = expect(before.declarations != all.declarations &&
                                  !known(*without, counts),
                              "a name that nothing declares is known");
        const auto with = WrittenTypes::find(all, &kept);
        failures += expect(with != without && known(*with, counts),
                           "a new declaration is not known");
        failures += expect(WrittenTypes::find(all, &kept) == with,
                           "the same table was made twice");
        // So does a variable.
        WrittenTypes::Inputs unnamed = all;
        std::erase(unnamed.variables, "limit");
        const auto fewer = WrittenTypes::find(unnamed, &kept);
        failures += expect(unnamed.variables != all.variables &&
                               fewer != with && !known(*fewer, sizes),
                           "a variable that is not there is known");
        failures += expect(known(*WrittenTypes::find(all, &kept), sizes),
                           "a new variable is not known");
        WrittenTypes::Inputs elsewhere = all;
        elsewhere.target.os += "-other";
        const auto first = kept;
        failures += expect(WrittenTypes::find(elsewhere, &kept) != first,
                           "the table of another target was taken");
        failures += expect(WrittenTypes::find(all, nullptr) != first,
                           "a table was kept without a place for it");
        return failures;
      });
}

// The same while programs are analyzed: each kept table is made again and
// compared. The constants are those of variables, of a class, of an expanded
// loop beside macros, and of the library.
GTI_UNIT_TEST(region_written_types_stay_right) {
  struct Compare {
    Compare() { WrittenTypes::compareKept = 0; }
    ~Compare() { WrittenTypes::compareKept = -1; }
  } compare;
  int failures = 0;
  for (const char *source : {
           R"(import std.algorithm;
import std.vector;
int main() {
  std::vector<int> source = {1, 2};
  mut std::vector<int> target = {0, 0};
  std::copy(source.begin(), source.end(), target.begin_mut());
  return target[1] - 2;
}
)",
           R"(import std.meta;
constexpr int twice(int x) { return x * 2; }
struct Counter { int left; int right; };
#macro int look(int value) {
  mut int sum = value;
  if (sum > 0) { sum += twice(4); }
  return sum;
}
constexpr int four = twice(2);
int first = look!(four);
class Pair { public: static constexpr int size = twice(four); };
int fields() {
  mut int sum = 0;
  constexpr for (auto field : std::meta::fields_of<Counter>()) {
    constexpr int more = twice(1);
    sum += more;
  }
  return sum;
}
constexpr int eight = twice(four);
int main() { return first + look!(1) + Pair::size + eight + fields() - 41; }
)"}) {
    const int before = WrittenTypes::compareKept;
    failures += inspect(
        source,
        [](RegionSchemeProvider &, const HirProgram &, const MirProgram &) {
          return 0;
        },
        {}, {}, "std/thread.gti", "made-up.gti", true);
    failures += expect(WrittenTypes::compareKept > before, "no table was kept");
  }
  return failures;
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
        const WrittenTypes types({schemes.declarations(), hir, mir.target()});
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

// A closure in the condition of an `if constexpr` has a body of its own, which
// the compiler does not answer.
// Changed: the condition is a closure from another function. No program gets
// there: a condition with a closure is no constant (GTI-S2057).
GTI_UNIT_TEST(region_made_up_closure_in_a_condition) {
  return inspect(
      R"(class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
  static constexpr int many() { return 2; }
};
int answered() { if constexpr (View::many() == 2) { return 1; } return 0; }
int runs() { if ([]() -> int { return View::many(); }() == 2) { return 1; } return 0; }
int main() { return answered() + runs() - 2; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const WrittenTypes types({schemes.declarations(), hir, mir.target()});
        const auto branches =
            [](const HirFunctionInstance *one) -> const IfStmt * {
          if (one)
            for (const HirStatement &statement : one->body.statements)
              if (const auto *found = stmtAs<IfStmt>(statement.source))
                return found;
          return nullptr;
        };
        const auto *answered = function(hir, "answered");
        const auto *into = branches(answered);
        const auto *from = branches(function(hir, "runs"));
        if (!into || !from)
          return expect(false, "no conditions");
        const auto noted = [&] {
          const auto reason =
              types.reason(answered->source, nullptr, answered->body, {});
          return reason && reason->contains("a member of View");
        };
        int failures = expect(!noted(), "a constant condition is in question");
        auto &one = const_cast<ExprPtr &>(into->condition());
        auto &other = const_cast<ExprPtr &>(from->condition());
        one.swap(other);
        failures += expect(noted(), "a closure counts as a constant");
        one.swap(other);
        return failures;
      });
}

// Whoever calls through a function pointer runs one of the functions that were
// made into one. A pointer from nowhere can be any other.
// Changed: `chosen` is a function without a body in this program. No program
// gets there: only the standard library can name the type, and no C function
// can have it, or a class that holds it, in its signature (GTI-S2054).
GTI_UNIT_TEST(region_made_up_function_pointer_from_nowhere) {
  return inspect(
      R"(import std.functional;
int main() { return std::called() - 1; }
)",
      [&](RegionSchemeProvider &, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *chosen = function(hir, "chosen");
        if (!chosen)
          return expect(false, "no function");
        MirProgram changed = mir;
        for (const MirFunctionInstance &one : changed.functionInstances())
          if (one.id == chosen->id)
            const_cast<MirFunctionInstance &>(one).definitionKind =
                MirDefinitionKind::Declaration;
        return expect(ClosedCalls(hir, mir).closed(),
                      "the real program is not known as a whole") +
               expect(!ClosedCalls(hir, changed).closed(),
                      "a pointer from nowhere was not noticed");
      },
      {}, R"(
export namespace std {
int one(int x) { return x; }
gti_internal::function_pointer<int(int)> chosen() {
  return gti_internal::function_pointer_from_item<int(int)>(one);
}
int called() {
  gti_internal::function_pointer<int(int)> pointer = chosen();
  return gti_internal::function_pointer_invoke(pointer, 1);
}
}
)",
      "std/functional.gti");
}

// Making an object runs a constructor. If MIR does not say which, nobody knows
// what runs.
// Changed: the constructor that one `Construct` names.
// No program was found: the nine that get to the line all name it, or copy or
// move an object without own code.
GTI_UNIT_TEST(region_made_up_object_without_a_constructor) {
  return inspect(
      R"(mut int made = 0;
class Box {
public:
  int n;
  Box(int n) : n(n) { made = made + n; }
};
int make() { Box box{2}; return box.n; }
int main() { return make() - 2; }
)",
      [&](RegionSchemeProvider &, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *make = function(hir, "make");
        if (!make)
          return expect(false, "no function");
        MirProgram changed = mir;
        MirInstructionId construction = 0;
        for (MirBlock &block : bodyOf(changed, *make).blocks)
          for (MirInstruction &one : block.instructions)
            if (one.kind == MirInstructionKind::Construct) {
              one.constructorTarget.reset();
              construction = one.id;
            }
        const auto unknown = [&](const MirProgram &program) {
          mir_detail::MirInvocationQueries queries(program);
          const auto rows = bodyGlobalInvocations(
              *findMirBody(program, {MirBodyKind::Function, make->id}), hir,
              program, queries);
          return std::ranges::any_of(rows, [&](const GlobalInvocation &row) {
            return row.instruction == construction && !row.direct.known;
          });
        };
        return expect(construction != 0, "no object") +
               expect(!unknown(mir), "a real constructor is not known") +
               expect(unknown(changed), "an unknown constructor runs nothing");
      });
}

// A store of programs that an earlier compilation has verified does not say
// what the lifetime check thinks of them.
// The case asks `SemanticVisitor` directly. No program gets there:
// `Frontend` already takes the store away (frontend.cpp:2512).
GTI_UNIT_TEST(region_made_up_store_of_verified_programs) {
  int failures = 0;
  for (const bool first : {true, false})
    for (const bool native : {true, false}) {
      const auto cache = std::make_shared<MirVerificationCache>();
      SemanticVisitor visitor;
      if (first)
        visitor.setNativeBorrowCheck(native);
      visitor.setProceduralVerificationCache(cache);
      if (!first)
        visitor.setNativeBorrowCheck(native);
      failures += expect((cache.use_count() == 1) == native,
                         "the check has the wrong store");
    }
  return failures;
}

// A body for a type that is not known yet may name it. Then nothing in the body
// has that type, or the check would have to know what it holds.
// Changed: the type of what `one` computes, in a program that is taken for the
// one of a constant. No program was found: the two that get to the line have
// no value of such a type.
GTI_UNIT_TEST(region_made_up_value_of_an_open_type) {
  return inspect(
      R"(int one(int x) { return x + 1; }
int main() { return one(1) - 2; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *one = function(hir, "one");
        if (!one)
          return expect(false, "no function");
        MirProgram changed = mir;
        int values = 0;
        for (MirValue &value : bodyOf(changed, *one).values) {
          value.info.type = SemanticType::typeParameter(1);
          ++values;
        }
        const auto judged = [&](const MirProgram &program) {
          TypeTable types(program, schemes);
          types.staged = true;
          return generateBody(hir, program, types,
                              {MirBodyKind::Function, one->id}, {}, {},
                              &one->body, {})
              .unsupported;
        };
        return expect(values != 0, "no value to change") +
               expect(judged(mir).empty(), "the real body has an open type") +
               expect(judged(changed).contains(std::string(openType)),
                      "a value of an open type was not noticed");
      });
}

// The initializers of a class that nobody uses with a type have open types.
// That is no reason against them, but every other one is.
// Changed: `Box<int>` is taken for `Box<T>` without a constructor, and its
// values have the type of a closure that the program does not have. No program
// was found: none that was tried has such a class in MIR.
GTI_UNIT_TEST(region_made_up_initializers_of_an_open_class) {
  return inspect(
      R"(class Box<T> {
public:
  T item;
  mut int count = 1 + 1;
  Box(T item) : item(item) {}
};
int main() { return Box<int>(2).count - 2; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        MirProgram changed = mir;
        const_cast<std::vector<MirConstructorInstance> &>(
            changed.constructorInstances())
            .clear();
        MirBody *body = nullptr;
        HirClassInstanceId box = 0;
        for (const MirClassInstance &one : changed.classInstances()) {
          if (one.type.arguments.size() != 1 ||
              one.type.arguments.front() != SemanticType::Int32)
            continue;
          box = one.id;
          const_cast<MirClassInstance &>(one).type.arguments = {
              SemanticType::typeParameter(1)};
          body = const_cast<MirBody *>(
              findMirBody(changed, {MirBodyKind::FieldInitializers, box}));
        }
        if (!body || body->values.empty())
          return expect(false, "no initializers");
        const auto known =
            std::ranges::find(hir.classInstances(), box, &HirClassInstance::id);
        if (known == hir.classInstances().end())
          return expect(false, "no class");
        const auto judged = [&] {
          TypeTable types(changed, schemes);
          return generateBody(hir, changed, types,
                              {MirBodyKind::FieldInitializers, box}, {}, {},
                              &known->fieldInitializers, {})
              .unsupported;
        };
        const auto plain = judged();
        for (const auto &[reason, count] : plain)
          std::cerr << reason << '\n';
        for (MirValue &value : body->values)
          value.info.type = SemanticType::Lambda;
        return expect(plain.empty(), "the open class has a reason") +
               expect(judged().contains(std::string(undefinedClosure)),
                      "a closure without a definition was not noticed");
      });
}

// `T<a>` says that all that is in a `T` outlives `a`. The check asks for it
// where the variable begins.
// Changed: nothing gives `two` its value, but it is still read. No program was
// found: MIR stores a value in every variable that it reads.
GTI_UNIT_TEST(region_made_up_variable_that_never_begins) {
  const char *const reason = "a lifetime written for a local without storage";
  return inspect(
      R"(struct View<lifetime a> { int&<a> number; View(int&<a> number) : number(number) {} };
int use<T>(T& item) { return 1; }
int keeps<T, lifetime a>(T<a> item) { T<a> two = item; return use(two); }
int main() { int x = 1; return keeps(View<_>(x)) - 1; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *keeps = function(hir, "keeps");
        if (!keeps)
          return expect(false, "no function");
        const auto two = std::ranges::find_if(
            keeps->body.bindings, [](const HirBinding &binding) {
              return binding.variable &&
                     binding.variable->name().lexeme == "two";
            });
        if (two == keeps->body.bindings.end())
          return expect(false, "no variable");
        MirProgram changed = mir;
        MirBody &body = bodyOf(changed, *keeps);
        std::size_t stores = 0;
        for (MirBlock &block : body.blocks)
          stores +=
              std::erase_if(block.instructions, [&](const MirInstruction &one) {
                if (!one.destination)
                  return false;
                const auto place = std::ranges::find(
                    body.places, *one.destination, &MirPlace::id);
                return place != body.places.end() &&
                       place->root == MirPlaceRootKind::Binding &&
                       place->binding == two->id;
              });
        return expect(stores != 0, "no store into the variable") +
               expect(!unproven(checkRegions(hir, mir, schemes),
                                MirBodyKind::Function, reason),
                      "the real variable has no storage") +
               expect(unproven(checkRegions(hir, changed, schemes),
                               MirBodyKind::Function, reason),
                      "a variable that never begins was not noticed");
      });
}

// What a C function gives back can be a function pointer from nowhere, however
// deep it is inside. The check says so itself.
// Overlooked: the rule that no such type is in the signature of a C function
// (GTI-S2054). With it no program gets there.
GTI_UNIT_TEST(region_function_pointer_inside_a_foreign_result) {
  const auto closed = [](const std::string &declarations,
                         const std::string &result) {
    bool known = false;
    const int failures = inspect(
        "import std.functional;\n" + declarations + "\nextern \"C\" { " +
            result + " chosen(); }\nint main() { " + result +
            " got = unsafe { chosen() }; return 0; }\n",
        [&](RegionSchemeProvider &, const HirProgram &hir,
            const MirProgram &mir) {
          known = ClosedCalls(hir, mir).closed();
          return 0;
        },
        "GTI-S2054");
    return failures == 0 ? std::optional(known) : std::nullopt;
  };
  const std::string pointer = "std::function_ptr<int(int)>";
  const std::string holder = "class Holder { public: " + pointer +
                             " f; Holder(" + pointer + " f) : f(f) {} };\n";
  int failures = 0;
  const auto check = [&](const std::string &declarations,
                         const std::string &result, bool expected) {
    if (closed(declarations, result) == expected)
      return;
    std::cerr << "wrong answer for " << result << '\n';
    ++failures;
  };
  check("", pointer, false);
  check("", pointer + "*", false);
  check(holder, "Holder", false);
  check(holder + "class Outer { public: Holder h; Outer(Holder h) : h(h) {} };",
        "Outer", false);
  check(holder + "class Child : public Holder { public: Child(" + pointer +
            " f) : Holder(f) {} };",
        "Child", false);
  check("enum class Some { One(" + pointer + " f), None };", "Some", false);
  check("class Box<T> { public: int n; Box(int n) : n(n) {} };",
        "Box<" + pointer + ">", false);
  check("", "int", true);
  check(
      "class Pair { public: int a; int* b = nullptr; Pair(int a) : a(a) {} };",
      "Pair", true);
  check("class Box<T> { public: int n; Box(int n) : n(n) {} };", "Box<int>",
        true);
  check("enum class Some { One(int f), None };", "Some", true);
  return failures;
}

// What a call through a pointer can run is known only if the whole program is
// here. In a program with a part left out, the pointer can be to any function,
// so nothing may stay borrowed that one can change.
// Changed: one fact at a time says that a part is missing. The program itself
// is accepted, for `run` can only be `other`. No build with the check leaves a
// body out: Frontend asks for every body then, reuses none of an earlier build
// and binds no package (frontend.cpp, where `borrowCheck.require` is read).
GTI_UNIT_TEST(region_made_up_program_with_a_part_left_out) {
  return inspect(
      R"(import std.functional;
class Num {
public:
  mut int v;
  Num(int v) : v(v) {}
  ~Num() {}
};
mut Num mine = Num(3);
int other(int x) { return x; }
int main() {
  Num own = Num(1);
  auto run = std::function_ptr<int(int)>(other);
  int& held = mine.v;
  int got = run(1);
  return held + got + own.v - 5;
}
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        int failures = 0;
        const auto accepted = [&](const MirProgram &program) {
          const auto report = checkRegions(hir, program, schemes);
          return std::ranges::all_of(report.bodies, [](const auto &body) {
            return body.name != "main" ||
                   body.verdict == RegionVerdict::Accepted;
          });
        };
        failures += expect(ClosedCalls(hir, mir).closed() && accepted(mir),
                           "the real program is not known as a whole");
        const auto open = [&](std::string_view what,
                              const MirProgram &program) {
          if (ClosedCalls(hir, program).closed() || accepted(program))
            failures += expect(false, what);
        };
        const auto omitted = [&](std::string_view what, const auto &instances) {
          if (instances.empty()) {
            failures += expect(false, "nothing to leave out");
            return;
          }
          auto &left = const_cast<bool &>(instances.back().bodyOmitted);
          const bool before = std::exchange(left, true);
          open(what, mir);
          left = before;
        };
        omitted("a function without its body", hir.functionInstances());
        omitted("a constructor without its body", hir.constructorInstances());
        omitted("a destructor without its body", hir.destructorInstances());
        const auto assumed = [&](std::string_view what, const auto &assume) {
          MirProgram changed = mir;
          assume(const_cast<HirProgram::AssumedPointerTargets &>(
              changed.assumedPointerTargets()));
          open(what, changed);
        };
        assumed("a function that another part points to",
                [&](auto &targets) { targets.functions.insert(1); });
        assumed("a closure that another part points to",
                [&](auto &targets) { targets.lambdas.insert(1); });
        assumed("a list of targets that is not whole",
                [&](auto &targets) { targets.incomplete = true; });
        assumed("a target without an instance",
                [&](auto &targets) { targets.recorded.insert("other"); });
        MirProgram changed = mir;
        const_cast<std::vector<MirBodyAddress> &>(changed.incompleteBodies())
            .push_back({MirBodyKind::Function, 1});
        open("a body that is not whole", changed);
        changed = mir;
        const_cast<std::optional<MirHostedStartupPlan> &>(
            changed.hostedStartupPlan())
            .reset();
        open("a program without a start", changed);
        return failures;
      });
}

// The element of a `constexpr for` is written by the compiler and brings no
// lifetime. Without that a valid program is refused. The call of `embed_bytes`
// is not in a lowered body, which has the array's `as_span` in its place
// (SemanticVisitor::Impl::analyzeEmbedBytes, HirLowering::lowerExpression). If
// it ever were, nothing would be known about it.
// Changed: what the signatures' description has judged is held back, so that
// the search of the body meets these names, and the second time the call of
// `embed_bytes` counts as lowered. No program was found that gets there.
GTI_UNIT_TEST(region_made_up_names_of_the_compiler) {
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gti-made-up-" + std::to_string(std::random_device{}()));
  std::filesystem::create_directory(directory);
  std::ofstream(directory / "ten.bin") << "ten bytes!";
  const int failures = inspect(
      R"(import std.span;
import std.meta;
struct Two { int a; int b; Two(int a, int b) : a(a), b(b) {} };
uint64_t size(std::span<uint8_t, static> data) { return data.size(); }
uint64_t read_ten() { return size(embed_bytes("ten.bin")); }
int count_fields() {
  mut int n = 0;
  constexpr for (auto field : std::meta::fields_of<Two>()) { n += 1; }
  return n;
}
int main() { return read_ten() == 10u64 ? count_fields() - 2 : 1; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const WrittenTypes types({schemes.declarations(), hir, mir.target()});
        int failures = 0;
        for (const char *name : {"read_ten", "count_fields"}) {
          const auto *one = function(hir, name);
          if (!one)
            return expect(false, "no function");
          if (const auto reason =
                  types.reason(one->source, nullptr, one->body, {}))
            failures += expect(false, (name + (": " + *reason)).c_str());
        }
        const auto *bytes = function(hir, "read_ten");
        HirBody changed = bytes->body;
        const auto *given = stmtAs<ReturnStmt>(
            bytes->source->body()->statements().front().get());
        const auto *outer =
            given ? exprAs<Call>(given->value().get()) : nullptr;
        const auto *read =
            outer ? exprAs<Call>(outer->arguments().front().get()) : nullptr;
        if (!read)
          return expect(false, "no `embed_bytes`");
        changed.values.push_back(changed.values.front());
        changed.values.back().source = read;
        const auto reason = types.reason(bytes->source, nullptr, changed, {});
        return failures + expect(reason && reason->contains("embed_bytes"),
                                 "a call of `embed_bytes` was not noticed");
      },
      {}, {}, "std/thread.gti", directory / "main.gti");
  std::filesystem::remove_all(directory);
  return failures;
}

// An operand of a kind that nobody knows has no access that could be judged.
// Two rules say so: the switch over the kinds, and the one that asks every
// operand with a place for its access.
// Changed: the operand of a `return` has a number that is no kind. No source
// program can have it: the switch in Generator::evaluateFor
// (regions/body.cpp) has a case for each kind, and each with a place makes an
// access.
GTI_UNIT_TEST(region_made_up_operand_of_an_unknown_kind) {
  return inspect(
      R"(int one(int x) { return x; }
int main() { return one(1) - 1; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *one = function(hir, "one");
        if (!one)
          return expect(false, "no function");
        MirProgram changed = mir;
        int operands = 0;
        for (MirBlock &block : bodyOf(changed, *one).blocks)
          if (block.terminator.value) {
            block.terminator.value->kind = static_cast<MirOperandKind>(99);
            ++operands;
          }
        const auto judged = [&](const MirProgram &program) {
          TypeTable types(program, schemes);
          return generateBody(hir, program, types,
                              {MirBodyKind::Function, one->id}, {}, {},
                              &one->body, {})
              .unsupported;
        };
        const auto reasons = judged(changed);
        return expect(operands != 0, "no operand to change") +
               expect(judged(mir).empty(), "the real body is not judged") +
               expect(reasons.contains("an operand of an unknown kind") ||
                          reasons.contains("an operand whose place is named "
                                           "without an access"),
                      "an operand of an unknown kind was not noticed");
      });
}

// A signature whose type argument nobody decided cannot be judged. Two rules
// say so: the layout of the parameter, and that of the type argument itself,
// which is only left out where no value has the type.
// Changed: the instance `only<int>` is taken for `only<T>`. No program was
// found: none that was tried has such an instance in MIR.
GTI_UNIT_TEST(region_made_up_signature_of_an_open_type) {
  return inspect(
      R"(class Box<T> { public: T item; Box(T item) : item(item) {} };
int only<T>(Box<T> box) { return 0; }
int main() { return only(Box<int>(1)); }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &,
          const MirProgram &mir) {
        const auto one = std::ranges::find_if(
            mir.functionInstances(), [](const MirFunctionInstance &function) {
              return function.typeArguments ==
                         std::vector<SemanticType>{SemanticType::Int32} &&
                     function.parameterTypes.size() == 1 &&
                     function.parameterTypes.front().kind ==
                         SemanticType::Class;
            });
        if (one == mir.functionInstances().end())
          return expect(false, "no function");
        const auto reasons = [&](MirFunctionInstance function,
                                 const SemanticType &type) {
          function.typeArguments = {type};
          function.parameterTypes.front().arguments = {type};
          TypeTable types(mir, schemes);
          std::vector<std::string> found;
          types.setReport(
              [&](std::string reason) { found.push_back(std::move(reason)); });
          if (!types.signature(
                  {SchemeOwner::Kind::Function, function.declaration},
                  MirBodyKind::Function, function.id, nullptr,
                  function.typeArguments, function.parameterTypes,
                  &function.returnType))
            found.emplace_back("no signature");
          types.setReport({});
          return found;
        };
        for (const std::string &reason : reasons(*one, SemanticType::Int32))
          std::cerr << reason << '\n';
        return expect(reasons(*one, SemanticType::Int32).empty(),
                      "the real signature is not known") +
               expect(std::ranges::contains(
                          reasons(*one, SemanticType::typeParameter(1)),
                          std::string(openType)),
                      "an open type was not noticed");
      });
}

// `relay` keeps in `slot` what `pick` gives back. For a `pick` with one
// lifetime it needs `n` to outlive that one, and that one what `slot` holds. So
// `n` has to outlive what `slot` holds, and `relay` says that too. A `pick` for
// any lifetime has no use for the first two, and the third must not get lost.
// Two rules keep it: a body asks for what follows from two needs, and it is
// only good for any lifetime if the callers know all that it then needs.
// Overlooked: GTI-S2046, which refuses such a result of `pick` in any program.
GTI_UNIT_TEST(region_made_up_need_that_follows_from_two) {
  return inspect(
      R"(import std.functional;
import std.memory;
class View<lifetime a> { public: int&<a> at; View(int&<a> at) : at(at) {} };
int& same(int& n) { return n; }
class Slot<lifetime o> {
  mut View<o> kept;
public:
  Slot(View<o> kept) : kept(kept) {}
  void put(View<o> next) mut { this.kept = next; }
  int value() { return this.kept.at; }
};
void relay<F>(F pick, int& n, mut Slot& slot) { slot.put(View(pick(n))); }
int main() {
  int first = 1;
  mut Slot slot{View(first)};
  {
    std::unique_ptr<int> boxed = std::make_unique<int>(2);
    relay(std::function_ptr<int&(int&)>(same), *boxed, slot);
  }
  return slot.value();
}
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        return expect(refused(checkRegions(hir, mir, schemes), "main",
                              "conflicts with a borrow"),
                      "a reference to a destroyed value was not noticed");
      },
      "GTI-S2046");
}
