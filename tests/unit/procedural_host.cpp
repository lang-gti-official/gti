// Prove native execution from a detached, verified procedural macro.
#include "../../src/compiler/llvm/coverage.h"
#include "../../src/compiler/llvm/session.h"
#include "../../src/compiler/procedural_lowering.h"
#include "../../src/compiler/procedural_mir_queries.h"
#include "../../src/compiler/verified_macro_unit.h"
#include "../../src/driver/procedural_library.h"
#include "gti/backend.h"
#include "gti/frontend.h"
#include "unit_test.h"
#include <fstream>
#include <iostream>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/Target/TargetMachine.h>
#include <set>
#include <tuple>

namespace {
using namespace lang;
std::shared_ptr<const VerifiedMacroUnit> fixture(TargetInfo target,
                                                 bool negative = false) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto stdlib = root / "stdlib";
  std::shared_ptr<const VerifiedMacroUnit> result;
  unsigned extractions = 0;
  FrontendOptions options;
  options.target = target;
  options.stopAfter = FrontendPhase::Semantics;
  options.onMacroUnit = [&](auto unit) {
    ++extractions;
    result = std::move(unit);
  };
  std::string extra = negative ? R"(
constexpr int data[2]={3,4};
constexpr int lookup(int n) {return data[n];}
constexpr int dependent(int n) {
  if(n==0) return 0;
  return lookup(n);
}
constexpr int recurse(int n) {
  if(n==0) return 0;
  return recurse(n-1);
}
constexpr bool flag(int n) {return n>0;}
int runtime(int n) {return n;}
constexpr int dormant(int n) {
  if(n==0) return 0;
  return runtime(n);
}
struct Guard {
  int n;
  constexpr Guard(int n) : n(n) {}
  ~Guard() { if(this.n<0) {int zero=0; int fail=1/zero;} }
};
constexpr int guarded(int n) { Guard g{n}; return n; }
)"
                               : "";
  std::string check = negative ? " || dependent(0)!=0 || recurse(0)!=0 || "
                                 "flag(0) || dormant(0)!=0 || guarded(1)!=1"
                               : "";
  const auto frontend = Frontend(options).analyze(
      root / "caller.gti",
      R"(import "library.gti"; int main(){return pick!({1});})",
      {stdlib / "prelude.gti"},
      {{(root / "library.gti").string(),
        R"(
export module library;
import std.syntax;
)" + extra + R"(
constexpr int twice(int x) {return x * 2;}
constexpr int shift(int n) {
  mut int v = twice(n);
  for (mut int i = 0; i < 6; i++) {
    if(i == n) break;
    v = v + i;
  }
  return v - 4;
}
constexpr int identity(int x) {return x;}
constexpr int ratio(int n) {
  if (n < 0) return 0;
  return 100 / (identity(n) - 2);
}
export #macro(proc) std::syntax::expr pick(std::syntax::tokens t) {
  auto start = 1u64;
  if (shift(3) != 5 || ratio(6) != 25)" +
            check +
            R"() return std::syntax::fail(std::syntax::location(t,start,2u64), "bad result");
  return std::syntax::parse(std::syntax::slice(t, start, 2u64));
}
)"}},
      {stdlib});
  if (!frontend.semanticValid) {
    for (const auto &d : frontend.diagnostics)
      std::cerr << d.message << '\n';
    return {};
  }
  if (extractions != 1)
    throw std::runtime_error("expected a single verified producer");
  return result;
}

using Unit = std::shared_ptr<const VerifiedMacroUnit>;

// The verified unit of a macro whose closure is the given library code.
Unit macroUnit(std::string_view code) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto stdlib = root / "stdlib";
  Unit result;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.onMacroUnit = [&](auto unit) { result = std::move(unit); };
  const auto frontend = Frontend(options).analyze(
      root / "caller.gti",
      R"(import "library.gti"; int main(){return pick!({1});})",
      {stdlib / "prelude.gti"}, {{(root / "library.gti").string(), R"(
export module library;
import std.syntax;
)" + std::string(code) + R"(
export #macro(proc) std::syntax::expr pick(std::syntax::tokens t) {
  auto v = h();
  return std::syntax::parse(std::syntax::slice(t, 1u64, 2u64));
}
)"}},
      {stdlib});
  if (!frontend.semanticValid)
    for (const auto &d : frontend.diagnostics)
      std::cerr << d.message << '\n';
  if (!result)
    throw std::runtime_error("missing macro unit");
  return result;
}
using Clock = std::chrono::steady_clock;
using Failure = ConstantEvaluationFailure;
using Library = driver::ProceduralLibrary;
void require(bool ok, std::string message) {
  if (!ok)
    throw std::runtime_error(message);
}
HirFunctionInstanceId find(const Unit &unit, std::string_view name) {
  for (const auto &fn : unit->program().functionInstances())
    if (unit->functionName(fn.id) == name)
      return fn.id;
  throw std::runtime_error("missing helper " + std::string(name));
}
ConstantValue integer(int64_t x) {
  return ConstantInteger{
      x < 0, static_cast<uint64_t>(x < 0 ? -x : x), {32, true}};
}

void compare(const MirConstantEvaluation &native,
             const MirConstantEvaluation &ref) {
  require(
      native.value == ref.value && native.failure == ref.failure &&
          native.function == ref.function && native.body == ref.body &&
          native.block == ref.block && native.instruction == ref.instruction &&
          native.steps == ref.steps &&
          native.exhaustedLimit == ref.exhaustedLimit &&
          native.detail == ref.detail &&
          native.calls.size() == ref.calls.size() &&
          native.omittedCalls == ref.omittedCalls,
      "native/interpreter mismatch at " + std::to_string(ref.function) + "/" +
          std::to_string(ref.block) + "/" + std::to_string(ref.instruction) +
          " step " + std::to_string(ref.steps) + " native " +
          std::to_string(native.steps) + " detail " + native.detail + " vs " +
          ref.detail);
  for (size_t i = 0; i < ref.calls.size(); ++i) {
    const auto &a = ref.calls[i], &b = native.calls[i];
    require(a.body == b.body && a.block == b.block &&
                a.instruction == b.instruction,
            "incorrect caller trace");
  }
}
void save(std::filesystem::path path, const std::string &bytes) {
  std::ofstream file(path, std::ios::binary);
  file << bytes;
  require(file.good(), "could not write inspection output");
}

void exercise(const Unit &unit, const std::string &name, int argc,
              char **argv) {
  const auto root = find(unit, name);
  const bool loop = name == "shift";
  const auto start = Clock::now();
  const ProceduralLowering plan(unit, root);
  require(plan.bodies().size() == 2,
          "expected exactly the root and its dependency");
  std::string ir;
  const auto object = ProceduralObject::emit(plan, &ir);
  const auto emitted = Clock::now();
  if (loop) {
    const auto &body = unit->program().findFunctionInstance(root)->body;
    unsigned boundaries = 0;
    for (const auto &block : body.blocks)
      for (const auto &op : block.instructions)
        if (op.kind == MirInstructionKind::Lifecycle)
          ++boundaries;
    require(boundaries > 0 && body.dropObligations.empty(),
            "missing scalar lifecycle schedule");
  }
  const auto has = [&](std::string_view s) {
    return ir.find(s) != std::string::npos;
  };
  require(has(plan.symbol()) && has("call i1 @gti.helper.") &&
              has("budget.exhausted") && has("check.failed") &&
              has(loop ? "llvm.smul.with.overflow.i32" : "sdiv i32") &&
              (!loop || has("llvm.sadd.with.overflow.i32")) && !has("main(") &&
              !has("gti_rt_") && !has("gti.failure.bytes") &&
              !has("evaluateMir") && !has(" = global ") &&
              !has("gti.helper." +
                   std::to_string(find(unit, loop ? "ratio" : "shift")) + "("),
          "unexpected host module for " + name);
  std::string error;
  const auto hostIdentity =
      queryLlvmBackendIdentity(unit->hostTarget(), {}, error);
  require(hostIdentity &&
              has("target triple = \"" + hostIdentity->triple + "\"") &&
              has("target datalayout = \"" + hostIdentity->dataLayout + "\""),
          "host target missing from object IR");
  const auto wrong =
      ProceduralLowering(unit, find(unit, loop ? "ratio" : "shift"));
  for (bool mismatch : {false, true}) {
    try {
      Library invalid(object, mismatch ? wrong : plan,
                      macro_abi::version + !mismatch);
      require(false, "accepted mismatched entry");
    } catch (const std::invalid_argument &) {
    }
  }
  Library::Inspection inspection;
  Library host(object, plan, macro_abi::version, &inspection);
  require(!inspection.library.empty(), "no linked library");
  // Parse caller values only after the library has been loaded.
  std::vector<int> inputs{1,         3,          6, -7, INT32_MIN,
                          INT32_MAX, 1073741823, 2, 8,  1};
  for (int i = 2; i < argc; ++i)
    inputs.push_back(std::stoi(argv[i]));
  bool checked = false, recovered = false;
  for (auto x : inputs) {
    const auto arg = integer(x);
    const auto run = [&](size_t steps, size_t depth) {
      auto native = host.invoke(x, steps, depth);
      auto ref = unit->evaluateHelper(root, {&arg, 1},
                                      {.steps = steps, .callDepth = depth});
      compare(native, ref);
      return native;
    };
    auto result = run(4096, 64);
    if (result) {
      if (checked)
        recovered = true;
      if (x == 6)
        require(result.value == integer(loop ? 23 : 25),
                "incorrect scalar answer");
    } else {
      require(result.failure ==
                  (loop ? Failure::IntegerOverflow : Failure::DivisionByZero),
              "wrong arithmetic failure");
      const auto *token =
          unit->location(result.body, result.block, result.instruction);
      require(token && token->line > 0, "unmapped failure");
      if (loop && x == INT32_MAX)
        require(result.function == find(unit, "twice") &&
                    result.calls.size() == 1,
                "lost nested failure");
      checked = true;
    }
    for (size_t steps = 0; steps <= result.steps; ++steps)
      (void)run(steps, 64);
    for (size_t depth = 0; depth <= 2; ++depth)
      (void)run(4096, depth);
    if (argc > 1) {
      std::cerr << name << " input=" << x << " steps=" << result.steps
                << " failure=" << int(result.failure);
      if (result.value) {
        auto v = std::get<ConstantInteger>(*result.value);
        std::cerr << " value=" << (v.negative ? "-" : "") << v.magnitude;
      } else
        std::cerr << " origin=" << result.function << "/" << result.block << "/"
                  << result.instruction << " line="
                  << unit->location(result.body, result.block,
                                    result.instruction)
                         ->line;
      std::cerr << " parity=ok\n";
    }
  }
  require(checked && recovered, "missing failure recovery");
  if (argc <= 1)
    return;
  const std::filesystem::path dir(argv[1]);
  save(dir / (name + ".o"), object.bytes());
  save(dir / (name + ".ll"), ir);
  save(dir / (name + (plan.host().os == "macos" ? ".dylib" : ".so")),
       inspection.library);
  for (auto &arg : inspection.command)
    std::cerr << arg << " ";
  std::cerr << "\n";
  constexpr int count = 10000;
  auto measure = [&](bool native) {
    uint64_t sum = 0;
    const auto begin = Clock::now();
    for (int k = 0; k < count; ++k) {
      const int x = 6 + (k % 127);
      const auto arg = integer(x);
      const auto r =
          native ? host.invoke(x) : unit->evaluateHelper(root, {&arg, 1});
      sum += std::get<ConstantInteger>(*r.value).magnitude;
    }
    return std::pair{Clock::now() - begin, sum};
  };
  auto [elapsed, a] = measure(true);
  auto [reference, b] = measure(false);
  require(a == b && a > 0, "repeated call checksum mismatch");
  auto us = [](auto duration) {
    return std::chrono::duration<double, std::micro>(duration).count();
  };
  std::cerr << name << " emit_us=" << us(emitted - start)
            << " link_us=" << us(inspection.link)
            << " load_us=" << us(inspection.load) << " calls=" << count
            << " native_us=" << us(elapsed)
            << " interpreter_us=" << us(reference) << " checksum=" << a << "\n";
}

GTI_UNIT_TEST(procedural_host) {
  auto target = parseTargetTriple(TargetInfo::host().os == "macos"
                                      ? "x86_64-unknown-linux-gnu"
                                      : "arm64-apple-macos");
  require(target.has_value(), "missing independent application target");
  auto unit = fixture(*target);
  require(unit && unit->program().target().os == target->os &&
              unit->hostTarget().os != target->os,
          "lost application target");
  exercise(unit, "shift", argc, argv);
  exercise(unit, "ratio", argc, argv);
  return 0;
}

// A failure the worker reports is accepted only where the plan makes it
// possible. A write through a borrowed payload rebuilds the payload's path
// node, so a rebuild that runs out there is a real outcome even in a
// closure with no fixed array and no field projection; a rebuild that runs
// out where nothing can be rebuilt, or with an impossible count, is not.
GTI_UNIT_TEST(procedural_failure_validation) {
  const auto store = [](const Unit &unit, std::string_view name) {
    const auto id = find(unit, name);
    const auto &body = unit->program().findFunctionInstance(id)->body;
    for (const auto &block : body.blocks)
      for (const auto &op : block.instructions)
        if (op.kind == MirInstructionKind::Assign && op.destination &&
            !body.findPlace(*op.destination)->projections.empty())
          return std::tuple{id, block.id, op.id};
    throw std::runtime_error("missing store in " + std::string(name));
  };
  // The calls from the macro to `fn` (the macro calls h, h calls fn).
  const auto call = [](const ProceduralLowering &plan,
                       HirFunctionInstanceId caller,
                       HirFunctionInstanceId callee) {
    const auto &body = plan.mir().findFunctionInstance(caller)->body;
    for (const auto &block : body.blocks)
      for (const auto &op : block.instructions)
        if (op.kind == MirInstructionKind::Call && op.functionTarget == callee)
          return std::array<uint64_t, 3>{
              plan.frame({MirBodyKind::Function, caller}), block.id, op.id};
    throw std::runtime_error("missing call");
  };
  const auto packet = [&](const ProceduralLowering &plan,
                          HirFunctionInstanceId fn, MirBlockId block,
                          MirInstructionId op, uint64_t steps, uint64_t limit) {
    std::vector<uint64_t> req(
        macro_abi::syntaxWords(macro_abi::maxSyntaxDepth()), 0);
    HirFunctionInstanceId middle = 0;
    for (const auto &instance : plan.mir().functionInstances())
      if (plan.mir().findFunctionInstance(instance.id) && [&] {
            for (const auto &bb : instance.body.blocks)
              for (const auto &row : bb.instructions)
                if (row.kind == MirInstructionKind::Call &&
                    row.functionTarget == fn)
                  return true;
            return false;
          }())
        middle = instance.id;
    const auto outer = call(plan, plan.root(), middle);
    const auto inner = call(plan, middle, fn);
    std::copy(outer.begin(), outer.end(), req.begin() + macro_abi::SyntaxWords);
    std::copy(inner.begin(), inner.end(),
              req.begin() + macro_abi::SyntaxWords + 3);
    req[macro_abi::StepLimit] = limit;
    req[macro_abi::DepthLimit] = 512;
    req[macro_abi::Steps] = steps;
    req[macro_abi::Depth] = 2;
    req[macro_abi::Failure] =
        uint64_t(ConstantEvaluationFailure::ResourceLimit);
    req[macro_abi::Owner] = plan.frame({MirBodyKind::Function, fn});
    req[macro_abi::Block] = block;
    req[macro_abi::Instruction] = op;
    req[macro_abi::Detail] = macro_abi::RebuildBudget;
    return req;
  };
  const auto refused = [](const ProceduralLowering &plan,
                          const std::vector<uint64_t> &req, const char *what) {
    try {
      (void)driver::decodeProceduralFailure(plan, req);
    } catch (const std::runtime_error &) {
      return;
    }
    throw std::runtime_error(std::string("accepted ") + what);
  };
  const auto payload = macroUnit(R"(
export enum E { none, one(bool a) };
constexpr void w(mut E& p) { switch (p) { case E::one(mut auto& f): { f = false; break; } default: { break; } } }
constexpr int r(E& p) { switch (p) { case E::one(auto& a): return a ? 1 : 2; default: return 0; } }
constexpr int h() { mut E p = E::one(true); w(p); return r(p); }
)");
  const auto plan = ProceduralLowering::macro(payload);
  const auto [fn, block, op] = store(payload, "w");
  const auto result = driver::decodeProceduralFailure(
      plan, packet(plan, fn, block, op, 36, 36));
  require(result.failure == Failure::ResourceLimit && result.steps == 36 &&
              result.exhaustedLimit == &CompileLimits::constexprSteps &&
              result.detail.empty() && result.instruction == op,
          "refused a rebuild through a borrowed payload");
  refused(plan, packet(plan, fn, block, op, 37, 36), "steps over the limit");
  refused(plan, packet(plan, fn, block, op, 30, 36),
          "a rebuild wider than any path node");
  // A store through a reference to a whole local selects no path node.
  const auto whole = macroUnit(R"(
constexpr void w(mut int& z) { z = 2; }
constexpr int h() { mut int x = 1; w(x); return x; }
)");
  const auto flat = ProceduralLowering::macro(whole);
  const auto id = find(whole, "w");
  const auto &body = whole->program().findFunctionInstance(id)->body;
  for (const auto &bb : body.blocks)
    for (const auto &row : bb.instructions)
      if (row.kind == MirInstructionKind::Assign)
        refused(flat, packet(flat, id, bb.id, row.id, 12, 12),
                "a rebuild where no path node exists");
  // A variant check's failure: at a terminator reading a pointer's referent
  // (a switch on *p), or at an access through a reference, and only in a
  // unit that borrows a variant's field, the one source of a payload node.
  const auto failing = [&](const ProceduralLowering &variants,
                           HirFunctionInstanceId target, MirBlockId at,
                           MirInstructionId row, Failure failure) {
    auto req = packet(variants, target, at, row, 10, 100);
    req[macro_abi::Failure] = uint64_t(failure);
    req[macro_abi::Detail] = 0;
    return req;
  };
  // A terminator reading a designator (a switch on a reference).
  const auto designating = [](const Unit &unit, HirFunctionInstanceId target) {
    const auto &body = unit->program().findFunctionInstance(target)->body;
    for (const auto &bb : body.blocks)
      if (bb.terminator.value &&
          procedural::readsDesignator(body, *bb.terminator.value))
        return bb.id;
    throw std::runtime_error("missing terminator");
  };
  // A refusal where native code could not check a path's variants.
  const auto unchecked = [&](const ProceduralLowering &variants,
                             HirFunctionInstanceId target, MirBlockId at,
                             MirInstructionId row) {
    auto req =
        failing(variants, target, at, row, Failure::UnsupportedExpression);
    req[macro_abi::Detail] = macro_abi::UncheckedVariant;
    return req;
  };
  const auto terminal = [](const Unit &unit, HirFunctionInstanceId target,
                           bool reads) {
    const auto &body = unit->program().findFunctionInstance(target)->body;
    for (const auto &bb : body.blocks)
      if (procedural::terminalRawRead(body, bb) == reads)
        return bb.id;
    throw std::runtime_error("missing terminator");
  };
  const auto borrowed = macroUnit(R"(
export enum E { none, one(int a) };
constexpr int t(const E* p) { unsafe { switch (*p) { case E::one(auto& a): return a; default: return 0; } } }
constexpr void w(mut int& z) { z = 2; }
constexpr int n(E& z) { switch (z) { case E::one(auto& a): return a; default: return 0; } }
constexpr int h() { mut E e = E::one(3); switch (e) { case E::one(mut auto& a): { w(a); break; } default: { break; } } return t(&e) + n(e); }
)");
  const auto checked = ProceduralLowering::macro(borrowed);
  require(checked.borrowsPayloads() && checked.checksVariants(),
          "missing variant checks");
  const auto reader = find(borrowed, "t");
  for (auto failure :
       {Failure::InvalidOperands, Failure::NonConstantReference}) {
    const auto decoded = driver::decodeProceduralFailure(
        checked,
        failing(checked, reader, terminal(borrowed, reader, true), 0, failure));
    require(decoded.failure == failure && decoded.steps == 10 &&
                decoded.instruction == 0,
            "refused a failure at a terminator reading a pointer's referent");
  }
  refused(checked,
          failing(checked, reader, terminal(borrowed, reader, false), 0,
                  Failure::InvalidOperands),
          "a variant failure at a terminator reading no pointer");
  const auto [writer, wblock, wop] = store(borrowed, "w");
  require(driver::decodeProceduralFailure(
              checked,
              failing(checked, writer, wblock, wop, Failure::InvalidOperands))
                  .failure == Failure::InvalidOperands,
          "refused a variant failure at a write through a reference");
  const auto switcher = find(borrowed, "n");
  const auto switched = designating(borrowed, switcher);
  require(driver::decodeProceduralFailure(
              checked,
              failing(checked, switcher, switched, 0, Failure::InvalidOperands))
                  .failure == Failure::InvalidOperands,
          "refused a variant failure at a terminator reading a reference");
  for (const auto &req : {unchecked(checked, writer, wblock, wop),
                          unchecked(checked, switcher, switched, 0)}) {
    const auto decoded = driver::decodeProceduralFailure(checked, req);
    require(decoded.failure == Failure::UnsupportedExpression &&
                decoded.detail == procedural::outsideProfile,
            "refused an unchecked variant at an access through a reference");
  }
  refused(checked,
          unchecked(checked, reader, terminal(borrowed, reader, false), 0),
          "an unchecked variant at a terminator reading no reference");
  // The same shapes without a payload borrow (a by-value binding).
  const auto copied = macroUnit(R"(
export enum E { none, one(int a) };
constexpr int t(const E* p) { unsafe { switch (*p) { case E::one(a): return a; default: return 0; } } }
constexpr void w(mut int& z) { z = 2; }
constexpr int n(E& z) { switch (z) { case E::one(a): return a; default: return 0; } }
constexpr int h() { mut int x = 1; w(x); E e = E::one(3); return t(&e) + x + n(e); }
)");
  const auto plain = ProceduralLowering::macro(copied);
  require(!plain.borrowsPayloads() && !plain.checksVariants(),
          "variant checks without a payload borrow");
  const auto copyReader = find(copied, "t");
  const auto copyTerminal = terminal(copied, copyReader, true);
  refused(plain,
          failing(plain, copyReader, copyTerminal, 0, Failure::InvalidOperands),
          "a variant failure in a unit without a payload borrow");
  require(driver::decodeProceduralFailure(
              plain, failing(plain, copyReader, copyTerminal, 0,
                             Failure::NonConstantReference))
                  .failure == Failure::NonConstantReference,
          "refused an ended referent at a terminator");
  const auto [copyWriter, cblock, cop] = store(copied, "w");
  refused(plain,
          failing(plain, copyWriter, cblock, cop, Failure::InvalidOperands),
          "a variant failure at a write in a unit without variant checks");
  const auto copySwitcher = find(copied, "n");
  const auto copySwitched = designating(copied, copySwitcher);
  refused(
      plain,
      failing(plain, copySwitcher, copySwitched, 0, Failure::InvalidOperands),
      "a variant failure at a terminator without variant checks");
  refused(plain, unchecked(plain, copyWriter, cblock, cop),
          "an unchecked variant in a unit without variant checks");
  refused(plain, unchecked(plain, copySwitcher, copySwitched, 0),
          "an unchecked variant at a terminator without variant checks");
  // Forming the address of a part of a pointer's referent resolves the
  // pointer, which may name no live object (Storage::Derive), through p[i]
  // as through *p; an addition resolves nothing.
  const auto derive = macroUnit(R"(
export class S { public: mut int a = 1; mut int[2] v = {2, 3}; constexpr S() {} };
constexpr int w(mut S& s) { unsafe { mut S* p = &s; int* q = &p[0].v[1]; int k = s.a; return k + 2; } }
constexpr int h() { mut S s{}; return w(s); }
)");
  const auto formed = ProceduralLowering::macro(derive);
  const auto wid = find(derive, "w");
  const auto &wbody = derive->program().findFunctionInstance(wid)->body;
  int addresses = 0;
  for (const auto &bb : wbody.blocks)
    for (const auto &row : bb.instructions) {
      auto req = packet(formed, wid, bb.id, row.id, 12, 64);
      req[macro_abi::Failure] =
          uint64_t(ConstantEvaluationFailure::NonConstantReference);
      req[macro_abi::Detail] = 0;
      if (row.operation == MirOperation::AddressOf &&
          row.operands.size() == 1 && row.operands.front().place &&
          procedural::derivedAddress(
              *wbody.findPlace(row.operands.front().place))) {
        ++addresses;
        require(driver::decodeProceduralFailure(formed, req).failure ==
                    Failure::NonConstantReference,
                "refused a pointer that names no object");
      } else if (row.kind == MirInstructionKind::Compute &&
                 row.operation == MirOperation::Add) {
        ++addresses;
        refused(formed, req, "a missing object at an addition");
      }
    }
  require(addresses == 2, "missing the derived address or the addition");
  // A destructor that writes its receiver rebuilds the cleanup's path, whose
  // nodes are as wide as the recipe selects: here a payload of three.
  const auto cleanups = macroUnit(R"(
export class Foo { public: mut int x = 1; constexpr Foo() {} ~Foo() { this.x = 0; } };
export enum E { none, a(Foo p, Foo q, Foo r) };
constexpr int h() { mut E e = E::a(Foo(), Foo(), Foo()); return 1; }
)");
  const auto wide = ProceduralLowering::macro(cleanups);
  require(wide.canRebuild(2) && !wide.canRebuild(3),
          "the rebuild bound is not the widest cleanup node");

  // A cleanup that cannot reach its destructor's receiver: the step limit,
  // with the cleanup level in Site.
  const auto lifetimes = macroUnit(R"(
import std.memory;
export class Foo { public: mut int x = 1; constexpr Foo() {} constexpr Foo(int k) : x(k) {} ~Foo() { this.x = 0; } };
export class H { public: mut Foo f = Foo(1); constexpr H() {} };
constexpr void replace(mut H& x) { x.f = Foo(2); }
constexpr void local() { mut Foo f = Foo(3); }
constexpr void holder() { mut H x{}; }
constexpr void owner() { mut std::unique_ptr<Foo> p = std::make_unique<Foo>(); }
constexpr int h() { mut H x{}; replace(x); local(); holder(); owner(); return x.f.x; }
)");
  const auto life = ProceduralLowering::macro(lifetimes);
  const auto site = [&](std::string_view name, MirInstructionKind kind) {
    const auto id = find(lifetimes, name);
    const auto &body = lifetimes->program().findFunctionInstance(id)->body;
    for (const auto &bb : body.blocks)
      for (const auto &row : bb.instructions)
        if (row.kind == kind && life.cleanup({MirBodyKind::Function, id}, row))
          return std::tuple{id, bb.id, row.id};
    throw std::runtime_error("missing cleanup in " + std::string(name));
  };
  const auto cleanup =
      [&](std::tuple<HirFunctionInstanceId, MirBlockId, MirInstructionId> at,
          uint64_t level, uint64_t steps = 40,
          uint64_t detail = macro_abi::CleanupPathBudget) {
        auto req = packet(life, std::get<0>(at), std::get<1>(at),
                          std::get<2>(at), steps, 40);
        req[macro_abi::Detail] = detail;
        req[macro_abi::Site] = level;
        return req;
      };
  const auto replaced =
      site("replace", MirInstructionKind::CleanupBeforeAssign);
  const auto reached =
      driver::decodeProceduralFailure(life, cleanup(replaced, 0));
  require(reached.failure == Failure::ResourceLimit && reached.steps == 40 &&
              reached.exhaustedLimit == &CompileLimits::constexprSteps &&
              reached.detail.empty(),
          "refused a replaced field's cleanup path");
  refused(life, cleanup(replaced, 0, 41), "a cleanup path over the limit");
  refused(life, cleanup(replaced, 0, 39), "a cleanup path below the limit");
  refused(life, cleanup(replaced, 1), "a cleanup level with no destructor");
  refused(life, cleanup(replaced, 1, 40, macro_abi::RebuildBudget),
          "Site on another budget");
  // A dropped local's own path is empty.
  refused(life, cleanup(site("local", MirInstructionKind::Drop), 0),
          "a dropped local's empty path");
  // A field's destructor, one level down, is reached through its node.
  const auto held = site("holder", MirInstructionKind::Drop);
  (void)driver::decodeProceduralFailure(life, cleanup(held, 1));
  refused(life, cleanup(held, 0), "a level with no destructor of its own");
  // The evaluator keeps no storage for a pack of references: entering a
  // body that binds one fails at its entry, with no detail. A body without
  // such a pack never fails there.
  {
    const auto packs = macroUnit(R"(
constexpr int pk2(int& x, int& y) { return x + y; }
constexpr int pk<Args...>(Args&... z) { return pk2(z...); }
constexpr int one(int& x) { return x; }
constexpr int h() { mut int a = 3; mut int b = 4; return one(a) + pk(a, b); }
)");
    const auto plan = ProceduralLowering::macro(packs);
    const auto at = [&](std::string_view name) {
      const auto callee = find(packs, name);
      auto req = packet(
          plan, callee,
          packs->program().findFunctionInstance(callee)->body.entry, 0, 10, 40);
      req[macro_abi::Failure] = uint64_t(Failure::UnsupportedType);
      req[macro_abi::Detail] = 0;
      return req;
    };
    const auto bound = driver::decodeProceduralFailure(plan, at("pk"));
    require(bound.failure == Failure::UnsupportedType && bound.detail.empty() &&
                bound.instruction == 0,
            "refused a pack of references at its body's entry");
    refused(plan, at("one"), "an entry type failure without a pack");
    auto inside = at("pk");
    inside[macro_abi::Instruction] = 1;
    refused(plan, inside, "a pack failure inside its body");
    auto detailed = at("pk");
    detailed[macro_abi::Detail] = macro_abi::ArgumentBudget;
    refused(plan, detailed, "a pack failure with a detail");
    auto deep = at("pk");
    deep[macro_abi::DepthLimit] = deep[macro_abi::Depth];
    refused(plan, deep, "a pack failure at the call-depth limit");
  }
  // An owner's pointee starts a new, empty path.
  refused(life, cleanup(site("owner", MirInstructionKind::Drop), 1),
          "a unique owner's pointee");
  // An object destroyed in place (std::destroy_at) is reached through the
  // pointer's designator: its own destructor is never a level 0 of its own,
  // while a field's destructor one level down is reached through its node.
  const auto destroys = macroUnit(R"(
import std.memory;
export class Foo { public: mut int x = 1; constexpr Foo() {} constexpr Foo(int k) : x(k) {} ~Foo() { this.x = 0; } };
export class H { public: mut Foo f = Foo(1); constexpr H() {} };
constexpr int h() {
  mut Foo f = Foo(3); mut H x{};
  unsafe { std::destroy_at(&f); std::construct_at(&f, Foo(4)); std::destroy_at(&x); std::construct_at(&x, H()); }
  return f.x;
}
)");
  const auto gone = ProceduralLowering::macro(destroys);
  // The destroy_at instance for Foo (its own destructor) or H (none).
  const auto destroyAt = [&](bool holder, uint64_t level) {
    for (const auto &instance : destroys->program().functionInstances())
      for (const auto &bb : instance.body.blocks)
        for (const auto &row : bb.instructions)
          if (const auto *recipe =
                  row.intrinsic == IntrinsicKind::ObjectDestroy
                      ? gone.cleanup({MirBodyKind::Function, instance.id}, row)
                      : nullptr;
              recipe && recipe->destructor.has_value() != holder) {
            auto req = packet(gone, instance.id, bb.id, row.id, 40, 40);
            req[macro_abi::Detail] = macro_abi::CleanupPathBudget;
            req[macro_abi::Site] = level;
            return req;
          }
    throw std::runtime_error("missing destroy_at");
  };
  refused(gone, destroyAt(false, 0), "an object destroyed in place at level 0");
  refused(gone, destroyAt(true, 0), "a level with no destructor of its own");
  (void)driver::decodeProceduralFailure(gone, destroyAt(true, 1));
  // The earlier form, an unsupported construct naming the level, is gone.
  for (uint64_t level : {0, 1}) {
    auto old = cleanup(replaced, 0, 40, level);
    old[macro_abi::Failure] = uint64_t(Failure::UnsupportedExpression);
    old[macro_abi::Site] = 0;
    refused(life, old, "an unsupported construct naming a cleanup level");
  }

  // A constructor publishes its mutable reference parameters into their
  // fields at entry, the k-th charging k (the fields its receiver already
  // holds, plus one), wherever the field sits in the layout.
  const auto entries = macroUnit(R"(
export class R2 { int k; mut int& a; int m; mut int& b; public: constexpr R2(mut int& x, mut int& y) : k(1), a(x), m(2), b(y) {} };
constexpr int h() { mut int x = 1; mut int y = 2; R2 r = R2(x, y); return x; }
)");
  const auto two = ProceduralLowering::macro(entries);
  const auto entry = [&](uint64_t remaining) {
    const auto caller = find(entries, "h");
    const auto &body = entries->program().findFunctionInstance(caller)->body;
    for (const auto &bb : body.blocks)
      for (const auto &row : bb.instructions)
        if (row.constructorTarget) {
          const auto *ctor = entries->program().findConstructorInstance(
              *row.constructorTarget);
          std::vector<uint64_t> req(
              macro_abi::syntaxWords(macro_abi::maxSyntaxDepth()), 0);
          const auto outer = call(two, two.root(), caller);
          const std::array<uint64_t, 3> inner{
              two.frame({MirBodyKind::Function, caller}), bb.id, row.id};
          std::copy(outer.begin(), outer.end(),
                    req.begin() + macro_abi::SyntaxWords);
          std::copy(inner.begin(), inner.end(),
                    req.begin() + macro_abi::SyntaxWords + 3);
          req[macro_abi::StepLimit] = 40;
          req[macro_abi::DepthLimit] = 512;
          req[macro_abi::Steps] = 40 - remaining;
          req[macro_abi::Depth] = 2;
          req[macro_abi::Failure] =
              uint64_t(ConstantEvaluationFailure::ResourceLimit);
          req[macro_abi::Owner] =
              two.frame({MirBodyKind::Constructor, *row.constructorTarget});
          req[macro_abi::Block] = ctor->body.entry;
          req[macro_abi::Detail] = macro_abi::FieldBudget;
          return req;
        }
    throw std::runtime_error("missing constructor call");
  };
  for (uint64_t remaining : {0, 1}) {
    const auto published =
        driver::decodeProceduralFailure(two, entry(remaining));
    require(published.failure == Failure::ResourceLimit &&
                published.exhaustedLimit == &CompileLimits::constexprSteps,
            "refused an entry publication's field charge");
  }
  refused(two, entry(2), "an entry field charge above its publications");

  // Main's constant text storage (Storage::ConstructText and DestroyChars):
  // each failure the host reports is accepted only at those calls, with the
  // evaluator's own message, and each other slot detail is refused there.
  {
    const auto texts = macroUnit(R"(
import std.string;
constexpr int h() { mut std::string s{"abc"}; s.append("de"); s.resize(1u64); return int(s.size()); }
)");
    const auto plan = ProceduralLowering::macro(texts);
    // The calls from the macro's root to a body, as the worker records them.
    const auto chain = [&](MirBodyAddress target) {
      using Path = std::vector<std::array<uint64_t, 3>>;
      std::vector<std::pair<MirBodyAddress, Path>> queue{
          {{MirBodyKind::Function, plan.root()}, {}}};
      for (std::size_t next = 0; next < queue.size(); ++next) {
        const auto [from, path] = queue[next];
        if (from == target)
          return std::optional<Path>(path);
        if (path.size() >= 16)
          continue;
        for (const auto &bb : findMirBody(plan.mir(), from)->blocks)
          for (const auto &row : bb.instructions) {
            MirBodyAddress to;
            if (row.kind == MirInstructionKind::Call && row.functionTarget)
              to = {MirBodyKind::Function, *row.functionTarget};
            else if (row.constructorTarget &&
                     (row.kind == MirInstructionKind::Construct ||
                      row.intrinsic == IntrinsicKind::ObjectConstruct ||
                      row.intrinsic == IntrinsicKind::ObjectConstructOwned))
              to = {MirBodyKind::Constructor, *row.constructorTarget};
            else
              continue;
            if (!findMirBody(plan.mir(), to) ||
                std::ranges::any_of(
                    queue, [&](const auto &seen) { return seen.first == to; }))
              continue;
            auto longer = path;
            longer.push_back({plan.frame(from), bb.id, row.id});
            queue.push_back({to, std::move(longer)});
          }
      }
      return std::optional<Path>();
    };
    const auto at = [&](IntrinsicKind kind, Failure failure, uint64_t detail) {
      // Only bodies the plan admitted have frames, and only called bodies
      // (an owner) have a frame number.
      for (const auto address : plan.bodies()) {
        if (!address.owner)
          continue;
        for (const auto &bb : findMirBody(plan.mir(), address)->blocks)
          for (const auto &row : bb.instructions)
            if (const auto path =
                    row.intrinsic == kind ? chain(address) : std::nullopt) {
              std::vector<uint64_t> req(
                  macro_abi::syntaxWords(macro_abi::maxSyntaxDepth()), 0);
              req[macro_abi::StepLimit] = 40;
              req[macro_abi::DepthLimit] = 512;
              req[macro_abi::Steps] = 40;
              for (std::size_t i = 0; i < path->size(); ++i)
                std::copy((*path)[i].begin(), (*path)[i].end(),
                          req.begin() + macro_abi::SyntaxWords + 3 * i);
              req[macro_abi::Depth] = path->size();
              req[macro_abi::Failure] = uint64_t(failure);
              req[macro_abi::Owner] = plan.frame(address);
              req[macro_abi::Block] = bb.id;
              req[macro_abi::Instruction] = row.id;
              req[macro_abi::Detail] = detail;
              return req;
            }
      }
      throw std::runtime_error("missing constant text storage call");
    };
    const auto construct = IntrinsicKind::ConstantConstructText;
    const auto destroy = IntrinsicKind::ConstantDestroyChars;
    const auto built = driver::decodeProceduralFailure(
        plan, at(construct, Failure::InvalidOperands, macro_abi::OccupiedSlot));
    require(built.failure == Failure::InvalidOperands &&
                built.detail ==
                    "Text construction requires vacant character slots.",
            "refused text construction over a live character");
    const auto ended = driver::decodeProceduralFailure(
        plan, at(destroy, Failure::InvalidOperands, macro_abi::VacantSlot));
    require(ended.failure == Failure::InvalidOperands &&
                ended.detail ==
                    "Character destruction requires live character slots.",
            "refused destroying a vacant character");
    for (const auto kind : {construct, destroy}) {
      const auto range = driver::decodeProceduralFailure(
          plan, at(kind, Failure::ResourceLimit, macro_abi::RangeBudget));
      require(range.failure == Failure::ResourceLimit &&
                  range.exhaustedLimit == &CompileLimits::constexprSteps &&
                  range.detail == "Constant MIR execution-step limit exceeded.",
              "refused a character count over the step limit");
      // The source interval (construction) or a count past INT64_MAX, and a
      // slot past the allocation's end.
      const auto bounds = driver::decodeProceduralFailure(
          plan, at(kind, Failure::InvalidOperands, 0));
      require(bounds.failure == Failure::InvalidOperands &&
                  bounds.detail.empty(),
              "refused an invalid character operand");
      // A local's characters end with their root.
      const auto local = driver::decodeProceduralFailure(
          plan, at(kind, Failure::UnsupportedType, macro_abi::IndexedLifetime));
      require(local.failure == Failure::UnsupportedType,
              "refused characters in a local");
      (void)driver::decodeProceduralFailure(
          plan, at(kind, Failure::NonConstantReference, 0));
      refused(plan,
              at(kind, Failure::NonConstantReference, macro_abi::VacantSlot),
              "ObjectDestroy's vacant-object form at a character call");
    }
    refused(plan,
            at(construct, Failure::InvalidOperands, macro_abi::VacantSlot),
            "a vacant slot named at text construction");
    refused(plan,
            at(destroy, Failure::InvalidOperands, macro_abi::OccupiedSlot),
            "an occupied slot named at character destruction");
  }
  return 0;
}

// ProceduralLowering::refusal() repeats, by instruction shape, the
// evaluator's checks that always refuse an owner allocation (the
// Construct/Call case and the AllocateUniqueOwner intrinsic in
// mir_constant_evaluator.cpp). Both directions are held to the evaluator:
// every allocation that refusal() names fails with UnsupportedExpression at
// that instruction when reached, and every allocation it leaves alone runs.
GTI_UNIT_TEST(procedural_refusal_matches_evaluator) {
  const auto unit = macroUnit(R"(
import std.memory;
class Sp { public: mut int v = 0; constexpr Sp(int x) { v = x; } };
class Pl { public: mut int v = 4; constexpr Pl() {} };
constexpr int s_obj(int n) { if (n == 1) { std::unique_ptr<Sp> p = std::make_unique<Sp>(Sp(5)); return p->v; } return 0; }
constexpr int s_ctor(int n) { if (n == 1) { std::unique_ptr<Sp> p = std::make_unique<Sp>(5); return p->v; } return 0; }
constexpr int s_default(int n) { if (n == 1) { std::unique_ptr<Pl> p = std::make_unique<Pl>(); return p->v; } return 0; }
constexpr int s_int(int n) { if (n == 1) { std::unique_ptr<int> p = std::make_unique<int>(7); return *p; } return 0; }
constexpr int s_int0(int n) { if (n == 1) { std::unique_ptr<int> p = std::make_unique<int>(); return *p; } return 0; }
constexpr int h() { return s_obj(0) + s_ctor(0) + s_default(0) + s_int(0) + s_int0(0); }
)");
  const auto plan = ProceduralLowering::macro(unit);
  struct Site {
    HirFunctionInstanceId fn;
    MirBlockId block;
    MirInstructionId op;
    bool refused;
  };
  std::vector<Site> sites;
  for (const auto &fn : unit->program().functionInstances())
    for (const auto &block : fn.body.blocks)
      for (const auto &op : block.instructions)
        if (op.intrinsic == IntrinsicKind::AllocateUniqueOwner)
          sites.push_back(
              {fn.id, block.id, op.id,
               plan.refusal(op) &&
                   *plan.refusal(op) == Failure::UnsupportedExpression});
  unsigned refused = 0, ran = 0;
  std::set<std::tuple<HirFunctionInstanceId, MirBlockId, MirInstructionId>>
      failed;
  for (const auto *name : {"s_obj", "s_ctor", "s_default", "s_int", "s_int0"}) {
    const auto arg = integer(1);
    const auto result = unit->evaluateHelper(find(unit, name), {&arg, 1});
    if (!result)
      require(result.failure == Failure::UnsupportedExpression,
              std::string(name) + " failed for another reason");
    if (!result)
      failed.insert({result.function, result.block, result.instruction});
  }
  for (const auto &site : sites) {
    const bool fails = failed.contains({site.fn, site.block, site.op});
    require(site.refused == fails,
            site.refused ? "refusal() names an allocation the evaluator runs"
                         : "the evaluator refuses an allocation refusal() "
                           "does not name");
    (site.refused ? refused : ran) += 1;
  }
  require(refused == 1 && ran >= 3 && failed.size() == 1,
          "expected one refused allocation and the rest run");
  return 0;
}

GTI_UNIT_TEST(procedural_host_admission) {
  auto unit = fixture(TargetInfo::host(), true);
  if (!unit)
    return 1;
  const auto refused = [](const Unit &input, HirFunctionInstanceId root) {
    try {
      (void)ProceduralLowering(input, root);
    } catch (const BackendUnsupportedError &) {
      return;
    }
    throw std::runtime_error("unexpected admission for " +
                             std::to_string(root));
  };
  refused({}, 1);
  refused(unit, 0);
  refused(unit, unit->entry());
  refused(unit, unit->program().functionInstances().size() + 1);
  for (auto name : {"lookup", "dependent", "recurse", "flag", "dormant",
                    "runtime", "guarded"})
    refused(unit, find(unit, name));
  const auto *guard =
      unit->program().findFunctionInstance(find(unit, "guarded"));
  require(!guard->body.dropObligations.empty(), "missing cleanup obligation");
  (void)ProceduralLowering(unit, find(unit, "shift"));
  // Apply the application admission predicate to actual syntax operations.
  unsigned operations = 0;
  const auto &macro = *unit->program().findFunctionInstance(unit->entry());
  for (const auto &block : macro.body.blocks)
    for (const auto &op : block.instructions)
      if (op.intrinsic != IntrinsicKind::None) {
        const auto &entry = llvm_detail::coverage(op.intrinsic);
        if (!entry.name.starts_with("Syntax"))
          continue;
        ++operations;
        require(LlvmCoverageUse{.entry = &entry,
                                .required = true,
                                .executable = true}
                    .unsupported(),
                "application admitted syntax");
      }
  require(operations > 0, "no procedural operations found");
  return 0;
}
} // namespace
namespace {
// Resolve's access word carries a whole referent's byte size below its flag
// bits: a referent of resolveSizeLimit bytes is refused where it is lowered
// (a borrow of *p, procedural.cpp), one byte smaller is lowered. A whole
// read moves a value, which objectLimit refuses at a smaller size, before
// the unit is lowered. Only emitted, never run.
GTI_UNIT_TEST(procedural_resolve_size) {
  static_assert(macro_abi::resolveSizeFits(macro_abi::resolveSizeLimit - 1) &&
                !macro_abi::resolveSizeFits(macro_abi::resolveSizeLimit) &&
                macro_abi::resolveSizeFits(macro_abi::objectLimit));
  const auto lowers = [](std::uint64_t size, std::string_view access,
                         std::string_view refusal =
                             "procedural access too large") {
    const auto unit = macroUnit(
        "export class Big { public: mut uint8_t[" + std::to_string(size) +
        "] a = {}; };\n"
        "constexpr int rd(Big& b) { return 1; }\n"
        "constexpr int h() { unsafe { Big* p = nullptr; " +
        std::string(access) + " } }\n");
    try {
      (void)ProceduralObject::emit(ProceduralLowering::macro(unit));
    } catch (const BackendUnsupportedError &e) {
      require(std::string_view(e.what()) == refusal,
              std::string("unexpected refusal: ") + e.what());
      return false;
    }
    return true;
  };
  require(lowers(macro_abi::resolveSizeLimit - 1, "return rd(*p);"),
          "borrow refused below the limit");
  require(!lowers(macro_abi::resolveSizeLimit, "return rd(*p);"),
          "borrow lowered at the limit");
  require(!lowers(macro_abi::objectLimit, "Big b = *p; return 1;",
                  "'h' uses a value of 8388608 bytes; the native engine allows "
                  "less than 8388608"),
          "whole read lowered at the object limit");
  return 0;
}
} // namespace
namespace {
// Emission refuses anything that may import (procedural.cpp requireInline).
// The object's own symbol table is still checked before it is linked, so a
// library call that code generation adds is refused, never bound and run.
GTI_UNIT_TEST(procedural_import_refused) {
  const auto target = TargetInfo::host();
  const auto machine = native_llvm::makeMachine(target, {});
  for (const char *import : {"trunc", "fmod", "memcpy", "__divti3"}) {
    llvm::LLVMContext context;
    llvm::Module module("import", context);
    module.setDataLayout(machine->createDataLayout());
    module.setTargetTriple(machine->getTargetTriple());
    auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    const auto external = llvm::GlobalValue::ExternalLinkage;
    auto *entry = llvm::Function::Create(type, external, "entry", module);
    auto *callee = llvm::Function::Create(type, external, import, module);
    llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
    ir.CreateCall(callee);
    ir.CreateRetVoid();
    llvm::SmallString<0> bytes;
    llvm::raw_svector_ostream stream(bytes);
    llvm::legacy::PassManager passes;
    require(!machine->addPassesToEmitFile(passes, stream, nullptr,
                                          llvm::CodeGenFileType::ObjectFile),
            "no object emission");
    passes.run(module);
    std::string refusal;
    try {
      verifyCompiledScalarObject(bytes.str(), target, {"entry"}, {});
    } catch (const std::invalid_argument &e) {
      refusal = e.what();
    }
    require(refusal.find(import) != std::string::npos,
            std::string("import not refused: ") + import);
  }
  // What emission allows and does not otherwise emit here needs no import.
  llvm::LLVMContext context;
  llvm::Module module("inline", context);
  module.setDataLayout(machine->createDataLayout());
  module.setTargetTriple(machine->getTargetTriple());
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false);
  auto *entry = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                                       "entry", module);
  llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
  ir.CreateMemSetInline(entry->getArg(0), llvm::Align(1), ir.getInt8(0),
                        ir.getInt64(4096));
  ir.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type *>{}, {});
  ir.CreateUnreachable();
  llvm::SmallString<0> bytes;
  llvm::raw_svector_ostream stream(bytes);
  llvm::legacy::PassManager passes;
  require(!machine->addPassesToEmitFile(passes, stream, nullptr,
                                        llvm::CodeGenFileType::ObjectFile),
          "no object emission");
  passes.run(module);
  verifyCompiledScalarObject(bytes.str(), target, {"entry"}, {});
  return 0;
}
} // namespace

namespace {
using namespace lang;
// A macro image whose data addresses a constant is a compiler defect
// (R-5): checkMacroImage throws ProceduralImageDefect naming the target,
// and the report the worker engine prints is an internal compiler error
// naming the macro. Text may be addressed; a declaration has no data.
GTI_UNIT_TEST(procedural_image_defect) {
  llvm::LLVMContext context;
  llvm::Module module("image", context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *ptr = llvm::PointerType::get(context, 0);
  const auto data = llvm::GlobalValue::PrivateLinkage;
  auto *text = new llvm::GlobalVariable(
      module, llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 1), true,
      data,
      llvm::ConstantAggregateZero::get(
          llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 1)),
      "gti.text.0");
  new llvm::GlobalVariable(module, ptr, true, data, text, "gti.constant.1");
  new llvm::GlobalVariable(module, i32, true,
                           llvm::GlobalValue::ExternalLinkage, nullptr,
                           "gti.constant.declared");
  checkMacroImage(module);
  auto *one = new llvm::GlobalVariable(module, i32, true, data,
                                       llvm::ConstantInt::get(i32, 3),
                                       "gti.constant.2");
  new llvm::GlobalVariable(
      module, llvm::StructType::get(context, {i32, ptr}), true, data,
      llvm::ConstantStruct::getAnon({llvm::ConstantInt::get(i32, 1), one}),
      "gti.constant.3");
  try {
    checkMacroImage(module);
    require(false, "an image addressing a constant was accepted");
  } catch (const ProceduralImageDefect &defect) {
    const std::string report =
        proceduralImageDefectReport("choose", defect.what());
    require(report == "internal compiler error: native code for the "
                      "procedural macro 'choose' is defective: its image "
                      "holds the address of gti.constant.2",
            report.c_str());
  }
  return 0;
}
} // namespace
