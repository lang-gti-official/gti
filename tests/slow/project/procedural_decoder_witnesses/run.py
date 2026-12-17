# One witness per failure kind the native decoder accepts only under a plan
# fact (src/driver/procedural_library.cpp). Each program is checked at the
# macro step budgets (or call depths) where the native host reports that kind,
# and one either side: both engines must give the same first failure, charge
# and diagnostics, and the named kind must actually occur, so a layout change
# that moves it fails here instead of passing silently.
#
# Kinds with no witness: UnpublishedPath and UnrootedAddress are compiler
# defects the decoder turns into internal errors, never a macro's outcome.

import os
from pathlib import Path
import re
import subprocess
import sys

gti = sys.argv[1]
template = Path("library.gti").read_text()
marker = "constexpr int helper() {\n  return 42;\n}"
assert template.count(marker) == 1 and template.count("// prelude\n") == 1
TRACE = r" steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)"
LARGE = 1000000

# macro_abi::Limit and ConstantEvaluationFailure, as the worker writes them.
KINDS = {
    "Argument": (4, 1), "Dispatch": (4, 2), "Depth": (4, 3), "Receiver": (4, 4),
    "Value": (4, 5), "Field": (4, 6), "Path": (4, 7), "Address": (4, 8),
    "Heap": (4, 9), "Rebuild": (4, 10), "Region": (4, 11), "Range": (4, 12),
    "PayloadSelect": (4, 15), "SwapLocate": (4, 16), "SwapPath": (4, 17),
    "CleanupDepth": (4, 18),
    # A destructor whose source body cannot run, at cleanup level 2.
    "CleanupLevel": (1, 2),
    "DestroyedReceiver": (1, 20), "IndexedLifetime": (2, 19),
    "VacantSlot": (3, 13), "NonConstantReference": (3, 0),
    "OccupiedSlot": (5, 14), "InvalidOperands": (5, 0),
    "IntegerOverflow": (6, 1), "RuntimeOnlyCall": (13, 0),
}

UNIQUE = "import std.memory;\n"
FOO = ("export class Foo { public: mut int x = 1; constexpr Foo() {} "
       "~Foo() { this.x = 0; } };\n")

# name: (prelude, body, limit option, {kind: [budgets]}, checked budgets)
# Budgets are the macro's own step budget (or the call depth); None means the
# kind occurs at a full budget.
WITNESSES = {
    "aggregate": (
        "export class P { public: int a; int b; int c; "
        "constexpr P(int x) : a(x), b(x), c(x) {} };",
        "P p = P(14); P q = p; return q.a + q.b + q.c;", "steps",
        {"Argument": [0], "Dispatch": [1], "Value": [8], "Field": [9]},
        [(0, 10)]),
    "swap_path": (
        UNIQUE + "export class H { public: mut std::unique_ptr<int> p; "
        "constexpr H(int v) : p(std::make_unique<int>(v)) {} };\n"
        "export class G { public: mut H h; constexpr G(int v) : h(H(v)) {} };",
        "mut G a = G(40); mut G b = G(2); a.h.p.swap(b.h.p); "
        "return *a.h.p + *b.h.p;", "steps",
        {"Path": [145], "Receiver": [151], "SwapPath": [173],
         "SwapLocate": [175], "Rebuild": [183]},
        [(144, 153), (172, 184)]),
    # A write through a borrowed payload binding rebuilds the payload's node.
    "payload_store": (
        "export enum E { none, one(bool a) };\n"
        "constexpr void w(mut E& p) { switch (p) { case E::one(mut auto& f): "
        "{ f = false; break; } default: { break; } } }\n"
        "constexpr int r(E& p) { switch (p) { case E::one(auto& a): "
        "return a ? 1 : 2; default: return 0; } }",
        "mut E p = E::one(true); w(p); return r(p) + 40;", "steps",
        {"Rebuild": [33]}, [(32, 34)]),
    "element_address": (
        "constexpr int id(int k) { return k; }",
        "mut int[3] a = {40, 41, 42}; int* p = &a[id(2)]; unsafe { return *p; }",
        "steps", {"Address": [20]}, [(19, 21)]),
    "payload_cleanup": (
        FOO + "export enum E { none, a(Foo p), b(Foo p, Foo q) };\n"
        "export class H { public: mut E e = E::none; constexpr H() {} };",
        "mut H h{}; h.e = E::b(Foo(), Foo()); return 42;", "steps",
        {"PayloadSelect": [45, 58], "CleanupLevel": [60]},
        [(44, 46), (57, 61)]),
    "region": (
        "import std.vector;",
        "mut std::vector<int> v{}; v.reserve(3u64); v.push_back(42); "
        "return v[0u64];", "steps", {"Region": [1641]}, [(1640, 1644)]),
    "relocation": (
        "import std.vector;",
        "mut std::vector<int> v{}; v.push_back(40); v.push_back(1); "
        "v.push_back(1); return v[0u64] + v[1u64] + v[2u64];", "steps",
        {"Range": [7259]}, [(7258, 7261)]),
    "heap": (
        "import std.vector;",
        "mut std::vector<int> v{}; v.reserve(70000u64); return 42;", "steps",
        {"Heap": None}, []),
    "depth": (
        "constexpr int down(int n) { if (n == 0) return 42; return down(n - 1); }",
        "return down(6);", "depth", {"Depth": [8]}, [(7, 9)]),
    "cleanup_depth": (
        FOO + "export enum E { none, a(Foo p) };\n"
        "constexpr int down(int n) { mut E e = E::a(Foo()); if (n == 0) "
        "return 42; return down(n - 1); }",
        "return down(6);", "depth", {"CleanupDepth": [10]}, [(9, 11)]),
    "destroyed_receiver": (
        "import std.vector;\nexport class Vr { public: mut std::vector<int> a{}; "
        "mut int b = 42; constexpr Vr() {} };",
        "{ mut Vr s{}; unsafe { std::destroy_at(&s.b); } } return 42;", "steps",
        {"DestroyedReceiver": None}, []),
    "indexed_lifetime": (
        "", "mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); "
        "return a[1];}", "steps", {"IndexedLifetime": None}, []),
    "vacant_slot": (
        "export class Em { public: constexpr Em() {} };",
        "mut Em a{}; unsafe { std::destroy_at(&a); std::destroy_at(&a); } "
        "return 42;", "steps", {"VacantSlot": None}, []),
    "vacant_reference": (
        "", "mut int a=42; unsafe {auto n=std::take_at(&a); int& r=a; "
        "std::construct_at(&a,n); return r;}", "steps",
        {"NonConstantReference": None}, []),
    "occupied_slot": (
        "", "mut int a=42; unsafe { std::relocate_at(&a, &a); } return a;",
        "steps", {"OccupiedSlot": None}, []),
    "pointer_past_end": (
        "", "mut int[2] a = {1, 2}; int* p = &a[0]; "
        "unsafe { int* q = p + 3; return 42; }", "steps",
        {"InvalidOperands": None}, []),
    "overflow": (
        "constexpr int id(int k) { return k; }",
        "int a = id(2147483647); return a + 1;", "steps",
        {"IntegerOverflow": None}, []),
    "runtime_call": (
        "int rt() { return 42; }", "return rt();", "steps",
        {"RuntimeOnlyCall": None}, []),
}


def run(engine, option, value):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
               GTI_TRACE_MACRO_UNITS="1")
    flag = "--constexpr-steps" if option == "steps" else "--constexpr-depth"
    done = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull,
                           flag, str(value)],
                          env=env, capture_output=True, text=True, timeout=120)
    log = done.stderr
    diagnostics = [row for row in log.splitlines()
                   if ": error[" in row or ": note:" in row]
    request = re.findall(r"macro-request request=\d+ producer=[0-9a-f]+ .* steps=(\d+)", log)
    trace = re.findall(r"macro-execution engine=" + engine + TRACE, log)
    if not request:
        # A budget too small to start the request.
        assert not trace and diagnostics and done.returncode, (engine, value, log)
        return None, None, diagnostics, None
    assert len(trace) == len(request) == 1, (engine, value, log)
    trace = tuple(map(int, trace[0]))
    assert done.returncode == (65 if trace[1] else 0), (engine, value, log)
    kind = re.findall(r"macro-native-failure failure=(\d+) detail=(\d+)", log)
    assert engine == "aot" or not kind, log
    kind = tuple(map(int, kind[0])) if kind else None
    return trace, int(request[0]), diagnostics, kind


def parity(name, option, value):
    interpreter = run("interpreter", option, value)
    native = run("aot", option, value)
    assert interpreter[0] == native[0] and interpreter[2] == native[2], (
        name, value, interpreter, native)
    return native


for name, (prelude, body, option, kinds, checked) in WITNESSES.items():
    Path("library.gti").write_text(template.replace("// prelude\n", prelude + "\n").replace(
        marker, "constexpr int helper() {\n  " + body + "\n}"))
    full = parity(name, "steps", LARGE)
    # --constexpr-steps bounds the whole compilation; the macro receives what
    # is left of it, so a macro budget b is the option b + offset.
    offset = LARGE - full[1] if option == "steps" else 0
    seen = {}
    for kind, budgets in kinds.items():
        if budgets is None:
            seen[kind] = [full[3]]
    for first, last in checked:
        for value in range(first, last + 1):
            seen.setdefault(value, parity(name, option, value + offset)[3])
    for kind, budgets in kinds.items():
        found = [seen[kind][0]] if budgets is None else [seen[b] for b in budgets]
        assert all(answer == KINDS[kind] for answer in found), (
            name, kind, budgets, found)
    print(name, "ok")
