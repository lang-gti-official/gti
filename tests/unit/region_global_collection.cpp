// Actual body accesses and calls form global effects; caller-owned references
// and local storage do not become ambient global roots.
#include "../../src/compiler/mir_invocation_queries.h"
#include "../../src/compiler/regions/globals.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <array>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

GTI_UNIT_TEST(region_global_effect_collection) {
  using namespace lang;
  RegionCheckReport report;
  std::map<std::string, RegionGlobalEffects> propagated;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    // Isolate propagation from acquisition and invocation classification. A
    // symbolic family must reach callers that have no local ambient loan.
    regions::GlobalEffectsTable local;
    for (const auto address : enumerateMirBodyAddresses(mir))
      local[{address.kind, address.owner}].known = true;
    for (const auto &function : hir.functionInstances()) {
      if (!function.source)
        continue;
      auto &row = local[{MirBodyKind::Function, function.id}];
      if (function.source->name().lexeme == "readLeaf") {
        row.invokesNativeCallbacks = true;
        row.accesses.readsForeign = true;
      }
      if (function.source->name().lexeme == "recursiveA") {
        row.invokesFunctionPointers = true;
        row.accesses.writesForeign = true;
      }
    }
    regions::TypeTable types(mir, schemes);
    const auto closure = regions::programGlobalEffects(hir, mir, local);
    for (const auto &function : hir.functionInstances())
      if (function.source)
        if (const auto row = closure.find({MirBodyKind::Function, function.id});
            row != closure.end())
          propagated.emplace(function.source->name().lexeme, row->second);
  };
  const auto result = Frontend(options).analyze("global-effects.gti", R"(
mut int changed = 1;
int fixed = 2;
int readLeaf() { return changed; }
int readChain() { return readLeaf(); }
void writeLeaf() { changed = 3; }
void writeChain() { writeLeaf(); }
class Writer { public: Writer() {} ~Writer() { changed = 9; } };
void cleanupWrite() { Writer instance{}; }
int&<static> returnedGlobal() { return fixed; }
int throughReference() { int& ref = fixed; return ref; }
int inputReference(int& input) { return input; }
int onlyLocal() { int local = 4; return local; }
void empty() {}
int callsEmpty() { empty(); return 1; }
int recursiveB(int n);
int recursiveA(int n) { if (n == 0) return changed; return recursiveB(n - 1); }
int recursiveB(int n) { return recursiveA(n); }
int main() { writeChain(); cleanupWrite(); return readChain() + onlyLocal() + callsEmpty() +
  inputReference(fixed) + throughReference() + returnedGlobal() + recursiveA(0); }
)");
  if (!gti_test::accepted(result) || !result.mirValid ||
      report.bodies.empty()) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  std::map<std::string, RegionGlobalEffects> rows;
  for (const auto &body : report.bodies) {
    if (body.verdict != RegionVerdict::Accepted) {
      std::cerr << formatRegionReport({{body}}, true);
      return 2;
    }
    rows.emplace(body.name, body.row.globals);
  }
  for (const char *name :
       {"readLeaf", "readChain", "writeLeaf", "writeChain", "throughReference",
        "inputReference", "onlyLocal", "callsEmpty", "recursiveA", "recursiveB",
        "cleanupWrite"})
    if (!rows.contains(name) || !rows.at(name).known) {
      std::cerr << name << " has no complete effects\n";
      return 3;
    }
  const auto &read = rows.at("readLeaf").accesses;
  const auto &write = rows.at("writeLeaf").accesses;
  if (read.reads.size() != 1 || !read.writes.empty() ||
      write.writes.size() != 1 || read.reads[0] != write.writes[0] ||
      rows.at("readChain").accesses != read ||
      rows.at("writeChain").accesses != write ||
      rows.at("cleanupWrite").accesses != write ||
      rows.at("recursiveA").accesses != read ||
      rows.at("recursiveB").accesses != read)
    return 4;
  for (const char *name : {"inputReference", "onlyLocal", "callsEmpty"})
    if (rows.at(name).accesses != RegionGlobalAccesses{})
      return 5;
  const auto &alias = rows.at("throughReference").accesses;
  if (alias.reads.size() != 1 || !alias.writes.empty() ||
      alias.reads[0].storage == read.reads[0].storage)
    return 6;
  // What never changes can be lent for good, so nobody has to know about it.
  if (!rows.contains("returnedGlobal") || !rows.at("returnedGlobal").known ||
      !rows.at("returnedGlobal").outputs.empty() ||
      !rows.at("returnedGlobal").accesses.writes.empty())
    return 7;
  for (const char *name : {"readLeaf", "readChain"}) {
    const auto &row = propagated.at(name);
    if (!row.known || !row.invokesNativeCallbacks ||
        !row.accesses.readsForeign || row.invokesFunctionPointers ||
        row.accesses.writesForeign)
      return 8;
  }
  for (const char *name : {"recursiveA", "recursiveB"}) {
    const auto &row = propagated.at(name);
    if (!row.known || !row.invokesFunctionPointers ||
        !row.accesses.writesForeign || row.invokesNativeCallbacks ||
        row.accesses.readsForeign)
      return 9;
  }
  if (propagated.at("onlyLocal") != RegionGlobalEffects{.known = true})
    return 10;
  return 0;
}

// A C call can re-enter through a previously registered callback. No local
// loan is needed for this dependency to reach callers in other packages.
GTI_UNIT_TEST(region_global_native_boundary) {
  using namespace lang;
  RegionCheckReport report;
  bool missingRejected = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    regions::TypeTable types(mir, schemes);
    mir_detail::MirInvocationQueries queries(mir);
    for (const auto &function : hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != "external")
        continue;
      const auto *caller = mir.findFunctionInstance(function.id);
      if (!caller)
        continue;
      const auto missing = regions::bodyGlobalInvocations(
          caller->body, HirProgram{}, mir, queries);
      missingRejected = missing.size() == 1 &&
                        missing.front().direct.accesses.readsAll &&
                        missing.front().direct.accesses.writesAll;
    }
    report = checkRegions(hir, mir, schemes);
  };
  // Without an entry this is a part of a program: another part can have given
  // C a function that writes the global.
  const auto result = Frontend(options).analyze("native-effects.gti", R"(
using Hook = () -> void;
extern "C" {
  void hook(Hook f, int32_t* value);
  int32_t other_count(int32_t value);
  void observe(const int32_t* value);
  void notify();
}
void pointerCall(const int32_t* value) { unsafe { observe(value); } }
void both(Hook f, int32_t* value) { unsafe { hook(f, value); } }
mut int changed = 0;
int borrowed() {
  int& ref = changed;
  notify();
  return ref;
}
int copied() { int& ref = changed; int copy = ref; notify(); return copy; }
int vouched() { int& ref = changed; unsafe { notify(); } return ref; }
int external() { return other_count(1); }
int forwarding() { return external(); }
)");
  if (!gti_test::accepted(result) || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  std::map<std::string, RegionGlobalEffects> rows;
  for (const auto &body : report.bodies)
    rows.emplace(body.name, body.row.globals);
  if (!missingRejected)
    return 5;
  // The block around the call answers for what C kept, here as in a program.
  for (const char *name : {"pointerCall", "vouched"}) {
    const auto &row = rows[name];
    if (!row.known || row.invokesNativeCallbacks ||
        !row.accesses.readsForeign || !row.accesses.writesForeign ||
        row.accesses.writesAll)
      return 3;
  }
  // C can also write through the pointer, so it counts as any code, not only as
  // what the program gave to C.
  const auto &both = rows["both"];
  if (!both.known || both.invokesNativeCallbacks || !both.accesses.readsAll ||
      !both.accesses.writesAll)
    return 7;
  bool guarded = false;
  for (const auto &body : report.bodies)
    if (body.name == "borrowed")
      guarded = body.verdict == RegionVerdict::Rejected &&
                body.unsupported.empty() && !body.errors.empty();
    else if ((body.name == "vouched" || body.name == "copied") &&
             body.verdict != RegionVerdict::Accepted)
      return 6;
  if (!guarded)
    return 4;
  for (const char *name : {"external", "forwarding"}) {
    const auto &row = rows[name];
    if (!row.known || !row.invokesNativeCallbacks ||
        !row.accesses.readsForeign || !row.accesses.writesForeign ||
        regionGlobalObligationsSatisfied(row, nullptr, nullptr)) {
      std::cerr << name << " lost its linked native callback obligation\n";
      return 2;
    }
  }
  return 0;
}

// In a complete program C can only call the functions that the program gives
// it.
GTI_UNIT_TEST(region_global_native_boundary_of_a_program) {
  using namespace lang;
  const auto verdict = [](std::string_view given,
                          std::string_view call = "notify();") {
    std::optional<RegionVerdict> found;
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      for (const auto &body : checkRegions(hir, mir, schemes).bodies)
        if (body.name == "borrowed")
          found = body.verdict;
    };
    options.overlook = [](const Diagnostic &) { return true; };
    (void)Frontend(options).analyze("native-program.gti",
                                    R"(
using Hook = () -> void;
extern "C" { void notify(); void hook(Hook f); }
mut int changed = 0;
mut int other = 0;
void changes() { changed = 1; }
void leaves() { other = 1; }
int borrowed() { int& ref = changed; )" +
                                        std::string(call) + R"( return ref; }
int main() { )" + std::string(given) + " return borrowed(); }\n");
    return found;
  };
  if (verdict("") != RegionVerdict::Accepted)
    return 1;
  if (verdict("unsafe { hook(leaves); }") != RegionVerdict::Accepted)
    return 2;
  if (verdict("unsafe { hook(changes); }") != RegionVerdict::Rejected)
    return 3;
  // The block around the call answers for what C kept.
  if (verdict("unsafe { hook(changes); }", "unsafe { notify(); }") !=
      RegionVerdict::Accepted)
    return 4;
  return 0;
}

// Only the program that uses a library knows what a callback, a virtual call or
// a destructor runs there. A conflict with that alone is left to the program,
// and an error where no program follows.
GTI_UNIT_TEST(region_global_left_to_the_program) {
  using namespace lang;
  std::map<std::string, RegionBodyReport> alone, followed;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const bool follows : {false, true})
      for (auto &body :
           checkRegions(hir, mir, schemes, false,
                        follows ? RegionProgram::Library : RegionProgram::Whole)
               .bodies)
        (follows ? followed : alone).emplace(body.name, body);
  };
  // The older rules refuse some of these before there is MIR.
  options.overlook = [](const Diagnostic &) { return true; };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "left-to-the-program.gti", R"(
import std.memory;
extern "C" { void notify(); }
class Job { public: Job() = default; virtual int run() { return 1; } };
mut int changed = 0;
void change() { changed = 1; }
int runs(Job& job) { return job.run(); }
int both(Job& job) { changed = 2; return job.run(); }
int left_virtual(Job& job) { int& ref = changed; int n = job.run(); return ref + n; }
int left_helper(Job& job) { int& ref = changed; int n = runs(job); return ref + n; }
int left_callback() { int& ref = changed; notify(); return ref; }
int left_destructor(mut std::unique_ptr<Job> job) { int& ref = changed; job.reset(); return ref; }
int fine_virtual(Job& job) { int copy = changed; return copy + job.run(); }
int wrong_direct() { int& ref = changed; change(); return ref; }
int wrong_both(Job& job) { int& ref = changed; int n = both(job); return ref + n; }
int wrong_beside(Job& job) { int& ref = changed; int n = job.run(); change(); return ref + n; }
int wrong_local() { mut int own = 1; int& ref = own; own = 2; return ref; }
)",
      {root / "prelude.gti"}, {}, {root});
  int failures = 0;
  for (const char *name : {"left_virtual", "left_helper", "left_callback",
                           "left_destructor", "fine_virtual", "wrong_direct",
                           "wrong_both", "wrong_beside", "wrong_local"}) {
    if (!alone.contains(name) || !followed.contains(name)) {
      std::cerr << name << " was not judged\n";
      for (const auto &diagnostic : result.diagnostics)
        std::cerr << diagnostic.message << '\n';
      return 1;
    }
    const std::string_view text(name);
    const auto &library = followed.at(name);
    const bool wrong = text.starts_with("wrong");
    const bool left = text.starts_with("left");
    if ((library.verdict == RegionVerdict::Accepted) == wrong ||
        (left && library.leftToProgram == 0) ||
        (text.starts_with("fine") && library.leftToProgram != 0) ||
        alone.at(name).leftToProgram != 0 ||
        alone.at(name).verdict != (wrong || left ? RegionVerdict::Rejected
                                                 : RegionVerdict::Accepted)) {
      std::cerr << name << ": alone "
                << static_cast<int>(alone.at(name).verdict) << ", in a library "
                << static_cast<int>(library.verdict) << " with "
                << library.leftToProgram << " left\n";
      ++failures;
    }
  }
  return failures;
}

// A library leaves to its program what only the program knows. What surely
// changes any global is not among it, wherever it stands beside such a call.
GTI_UNIT_TEST(region_global_certain_access_is_not_left_to_the_program) {
  using namespace lang;
  struct Part {
    std::string name;
    RegionGlobalAccesses accesses;
  };
  std::vector<Part> parts{{"nothing", {}}};
  for (const bool elsewhere : {false, true})
    for (const auto &[reads, writes] :
         {std::array{true, false}, {false, true}, {true, true}}) {
      Part part{elsewhere ? "elsewhere" : "certain", {}};
      part.name += reads ? " reads" : "";
      part.name += writes ? " writes" : "";
      part.accesses.readsAll = reads;
      part.accesses.writesAll = writes;
      part.accesses.chosenElsewhere = elsewhere;
      parts.push_back(part);
    }
  for (const char *name : {"one", "other"}) {
    Part read{std::string("reads ") + name, {}};
    read.accesses.reads = {{name, {}}};
    parts.push_back(read);
    Part write{std::string("writes ") + name, {}};
    write.accesses.writes = {{name, {}}};
    parts.push_back(write);
  }
  Part foreign{"foreign", {}};
  foreign.accesses.readsForeign = foreign.accesses.writesForeign = true;
  parts.push_back(foreign);

  const auto merged = [](RegionGlobalAccesses into,
                         const RegionGlobalAccesses &from) {
    regions::mergeAccesses(into, from);
    return into;
  };
  // The lists come in the order of the parts until a row is stored.
  const auto same = [](const RegionGlobalAccesses &left,
                       const RegionGlobalAccesses &right) {
    const auto row = [](const RegionGlobalAccesses &accesses) {
      RegionGlobalEffects effects{.known = true};
      effects.accesses = accesses;
      return canonicalRegionGlobalEffects(effects);
    };
    return left.chosenElsewhere == right.chosenElsewhere &&
           row(left) == row(right);
  };
  int failures = 0;
  const auto fail = [&](const std::string &what) {
    std::cerr << what << '\n';
    ++failures;
  };
  for (const Part &left : parts)
    for (const Part &right : parts) {
      const auto both = merged(left.accesses, right.accesses);
      const bool certain =
          left.name.starts_with("certain") || right.name.starts_with("certain");
      const bool elsewhere = left.name.starts_with("elsewhere") ||
                             right.name.starts_with("elsewhere");
      const std::string names = left.name + " + " + right.name;
      if (both.chosenElsewhere != (elsewhere && !certain))
        fail(names + (both.chosenElsewhere ? " is" : " is not") +
             " left to the program");
      if (both.readsAll !=
              (left.accesses.readsAll || right.accesses.readsAll) ||
          both.writesAll !=
              (left.accesses.writesAll || right.accesses.writesAll))
        fail(names + " loses an access");
      if (!same(both, merged(right.accesses, left.accesses)))
        fail(names + " depends on the order");
      for (const Part &last : parts)
        if (!same(merged(both, last.accesses),
                  merged(left.accesses, merged(right.accesses, last.accesses))))
          fail(names + " + " + last.name + " depends on the grouping");
    }
  return failures;
}

// What a raw pointer leads to is left to the unsafe block, but the pointer
// itself is read on the way.
GTI_UNIT_TEST(region_global_pointer_on_the_way) {
  using namespace lang;
  std::map<std::string, RegionBodyReport> bodies;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const auto &body : checkRegions(hir, mir, schemes).bodies)
      bodies.emplace(body.name, body);
  };
  options.overlook = [](const Diagnostic &) { return true; };
  (void)Frontend(options).analyze("pointer.gti", R"(
struct Node { mut int value = 0; mut Node* next = nullptr; };
mut Node* top = nullptr;
int direct() { unsafe { return top->value; } }
int nested() { unsafe { return top->next->value; } }
void store() { unsafe { top->value = 2; } }
int held() {
  mut Node*& place = top;
  int value = direct();
  place = nullptr;
  return value;
}
int main() { store(); return held() + nested(); }
)");
  for (const char *name : {"direct", "nested", "store"}) {
    const auto body = bodies.find(name);
    if (body == bodies.end() || !body->second.row.globals.known ||
        body->second.row.globals.accesses.reads.size() != 1 ||
        !body->second.row.globals.accesses.writes.empty()) {
      std::cerr << name << " does not say that it reads the pointer\n";
      return 1;
    }
  }
  // The pointer is lent for a change while the call reads it.
  const auto held = bodies.find("held");
  return held == bodies.end() || held->second.verdict != RegionVerdict::Rejected
             ? 2
             : 0;
}
