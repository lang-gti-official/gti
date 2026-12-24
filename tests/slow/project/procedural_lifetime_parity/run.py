"""Forced native procedural execution matches the interpreter on local
object lifetimes: references and pointers formed before or after take,
assignment, construction and destruction, through calls and reference
parameters. Each case's recorded interpreter result (steps, failure,
function, block, instruction) is checked under both engines at a budget one
above its charge. procedural_lifetime_budgets sweeps budget boundaries."""
CASES = {
    'ref_take_construct': ("mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); return r;}", (42, 3, 2, 1, 18)),
    'ptr_formed_vacant_assign': ("mut int a=42; unsafe {auto n=std::take_at(&a); auto p=&a; a=n; return *p;}", (57, 0, 0, 0, 0)),
    'ref_formed_vacant_construct': ("mut int a=42; unsafe {auto n=std::take_at(&a); int& r=a; std::construct_at(&a,n); return r;}", (17, 3, 2, 1, 9)),
    'ref_two_cycles': ("mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); auto m=std::take_at(&a); std::construct_at(&a,m); return r;}", (74, 3, 2, 1, 29)),
    'ref_replacement': ("mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); int& s=a; return s;}", (78, 0, 0, 0, 0)),
    'ref_call_stale': (["constexpr int get(int& r) { return r; }", "mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); return get(r);}"], (42, 3, 2, 1, 18)),
    'ref_param_take': (["constexpr int bump(mut int& r) { unsafe {auto n=std::take_at(&r); std::construct_at(&r,n);} return r; }", "mut int a=42; return bump(a);"], (37, 3, 5, 1, 5)),
    'raw_borrow_stale': ("mut int a=42; int o=8; unsafe {int& r=std::assume_ref(&a,o); auto n=std::take_at(&a); std::construct_at(&a,n); return r;}", (59, 3, 2, 1, 24)),
    'idx_ref_destroy': ("mut int[2] a={1,42}; unsafe {int& r=a[1]; std::destroy_at(&a[1]); return r;}", (36, 3, 2, 4, 15)),
    'idx_ref_element_assign': ("mut int[2] a={1,2}; unsafe {int& r=a[1]; auto p=&a[1]; *p=42; return r;}", (72, 0, 0, 0, 0)),
    'idx_sibling_ref': ("mut int[2] a={42,1}; unsafe {int& r=a[0]; std::destroy_at(&a[1]); return r;}", (36, 3, 2, 4, 15)),
    'param_ref_take_caller_read': (["constexpr int take(mut int& r) { unsafe { auto n=std::take_at(&r); return n; } }", "mut int a=42; auto t=take(a); return a;"], (27, 3, 2, 1, 8)),
    'param_ref_cycle_caller_ptr': (["constexpr int cycle(mut int& r) { unsafe { auto n=std::take_at(&r); std::construct_at(&r,n); } return 0; }", "mut int a=42; unsafe { auto p=&a; auto t=cycle(a); return *p; }"], (41, 3, 5, 1, 5)),
    'param_ptr_take_caller_read': (["constexpr int take(mut int* p) { unsafe { auto n=std::take_at(p); return n; } }", "mut int a=42; unsafe { auto t=take(&a); } return a;"], (26, 3, 2, 1, 9)),
    'ptr_take_assign': ("mut int a=42; unsafe {auto p=&a; auto n=std::take_at(p); a=n; return *p;}", (25, 3, 2, 1, 16)),
    'idx_take': ("mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); return a[1];}", (19, 2, 3, 1, 2)),
    'one_field_recv': (["class One { public: mut int x = 0; constexpr One() {} constexpr int grab() mut { unsafe { auto n=std::take_at(&this.x); return n; } } };", "mut One p{}; p.x=42; return p.grab();"], (31, 2, 4, 1, 2)),
    'one_field_nested': (["class In { public: mut int x = 0; constexpr In() {} constexpr int grab() mut { unsafe { auto n=std::take_at(&this.x); return n; } } }; class Out { public: mut In i{}; constexpr Out() {} constexpr int grab() mut { return this.i.grab(); } };", "mut Out p{}; p.i.x=42; return p.grab();"], (56, 2, 5, 1, 2)),
    'rel_whole': ("mut int a=0; mut int b=42; unsafe { std::destroy_at(&a); std::relocate_at(&a, &b); std::construct_at(&b, 1); } return a;", (87, 0, 0, 0, 0)),
    'record_construct': (["struct P { mut int x; mut int y; constexpr P(int a, int b) : x(a), y(b) {} };", "mut P s{1,41}; unsafe { std::destroy_at(&s); std::construct_at(&s, P(2,40)); } return s.x+s.y;"], (127, 0, 0, 0, 0)),
    'rel_stale_dst': ("mut int a = 42; mut int b = 1; unsafe { mut int* q = &b; std::destroy_at(&b); std::construct_at(&b, 3); std::destroy_at(&b); std::relocate_at(q, &a); std::construct_at(&a, 0); } return a + b;", (125, 0, 0, 0, 0)),
    'rec_field_ptr_after_take': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut Tw s{}; s.y = 42; unsafe { mut int* p = &s.y; auto n = std::take_at(&s); return *p; }"], (46, 3, 2, 1, 16)),
    'stale_ref_element_index': (["class S { public: mut int z = 4; mut int[3] v = {1, 2, 3}; constexpr S() {} };", "mut S s{}; mut int k=1; unsafe {S& r=s; auto n=std::take_at(&s); std::construct_at(&s,n); const int* z=&r.v[0]; return z[k];}"], (93, 5, 2, 2, 27)),
    'stale_ref_element_formed': (["class S { public: mut int z = 4; mut int[3] v = {1, 2, 3}; constexpr S() {} };", "mut S s{}; mut int k=1; unsafe {S& r=s; auto n=std::take_at(&s); std::construct_at(&s,n); const int* z=&r.v[k]; const int* y=&r.v[2]; return int(y-z);}"], (132, 5, 1, 6, 18)),
    'stale_ptr_offset': (["class S { public: mut int z = 4; mut int[3] v = {1, 2, 3}; constexpr S() {} };", "mut S s{}; mut int k=1; unsafe {const int* z=&s.z; auto n=std::take_at(&s); std::construct_at(&s,n); return z[k];}"], (85, 5, 2, 1, 22)),
}

import os
from pathlib import Path
import re
import subprocess
import sys

gti = sys.argv[1]
template = Path("library.gti").read_text()
marker = "constexpr int helper() {\n  return 42;\n}"
assert template.count(marker) == 1 and template.count("// prelude\n") == 1
TRACE = (r" steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)")


def run(engine, limit):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
               GTI_TRACE_MACRO_UNITS="1")
    done = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull,
                           "--constexpr-steps", str(limit)],
                          env=env, capture_output=True, text=True, timeout=60)
    log = done.stderr
    trace = re.findall(r"macro-execution engine=" + engine + TRACE, log)
    assert len(trace) == 1, (engine, limit, log)
    trace = tuple(map(int, trace[0]))
    request = re.findall(r"macro-request request=(\d+) producer=([0-9a-f]+) .* steps=(\d+)", log)
    outcome = re.findall(r"macro-outcome request=(\d+) producer=([0-9a-f]+) steps=(\d+) failure=(\d+) sealed=(\d+)", log)
    assert len(request) == len(outcome) == 1 and request[0][:2] == outcome[0][:2], (engine, log)
    assert outcome[0][2:] == (str(trace[0]), str(trace[1]), str(int(trace[1] == 0))), (engine, log)
    assert done.returncode == (65 if trace[1] else 0), (engine, limit, log)
    assert "macro-replay " not in log and "macro-orc " not in log, (engine, log)
    if engine == "aot":
        assert len(re.findall(r"macro-native request=" + request[0][0], log)) == 1, log
        assert "macro-run " not in log, log
    else:
        assert "macro-native " not in log, log
    diagnostics = [row for row in log.splitlines() if ": error[" in row or ": note:" in row]
    return trace, int(request[0][2]), diagnostics


def select(name):
    source = CASES[name][0]
    prelude, body = source if isinstance(source, list) else ("", source)
    Path("library.gti").write_text(template.replace("// prelude\n", prelude + "\n").replace(
        marker, "constexpr int helper() {\n  " + body + "\n}"))


def parity(name, limit):
    """Both engines give the same answer, first failure, charge and diagnostics."""
    interpreter = run("interpreter", limit)
    native = run("aot", limit)
    assert interpreter[0] == native[0] and interpreter[2] == native[2], (name, limit, interpreter, native)
    return interpreter


# The standard library's own constant initializers consume part of
# --constexpr-steps before the macro runs, and that part depends on the
# modules a case imports; measure it once per prelude.
LARGE = 1000000
offsets = {}


def offset(name):
    prelude = CASES[name][0][0] if isinstance(CASES[name][0], list) else ""
    if prelude not in offsets:
        offsets[prelude] = LARGE - run("interpreter", LARGE)[1]
        assert 0 < offsets[prelude] < 1000, offsets[prelude]
    return offsets[prelude]

for name, (_, expected) in CASES.items():
    select(name)
    trace = parity(name, offset(name) + expected[0] + 1)[0]
    assert trace == expected, (name, trace, expected)
