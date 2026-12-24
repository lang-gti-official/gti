"""Step-budget boundaries for native procedural lifetime parity. For every
case, the budget one below its charge and exactly its charge must give the same first failure and charge under both engines (the full
budget answers are recorded in tests/slow/project/procedural_lifetime_parity)."""
CASES = {
    'ref_take_construct': ("mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); return r;}", (42, 3, 2, 1, 18)),
    'ref_take_assign': ("mut int a=42; unsafe {int& r=a; auto p=&a; auto n=std::take_at(p); *p=n; return r;}", (26, 3, 2, 1, 17)),
    'ref_take_read': ("mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); return r;}", (21, 3, 2, 1, 12)),
    'ref_destroy_construct': ("mut int a=42; unsafe {int& r=a; std::destroy_at(&a); std::construct_at(&a,42); return r;}", (41, 3, 2, 1, 17)),
    'ref_destroy_assign': ("mut int a=42; unsafe {int& r=a; auto p=&a; std::destroy_at(p); *p=42; return r;}", (25, 3, 2, 1, 16)),
    'ref_destroy_default': ("mut int a=42; unsafe {int& r=a; std::destroy_at(&a); std::construct_at(&a); return r+42;}", (34, 3, 2, 1, 15)),
    'ref_assign_only': ("mut int a=42; unsafe {int& r=a; auto p=&a; *p=41; return r+1;}", (55, 0, 0, 0, 0)),
    'ref_write_through': ("mut int a=1; mut int& r=a; r=42; return a;", (45, 0, 0, 0, 0)),
    'ref_after_take_assign': ("mut int a=42; unsafe {auto n=std::take_at(&a); a=n; int& r=a; return r;}", (56, 0, 0, 0, 0)),
    'ref_after_take_construct': ("mut int a=42; unsafe {auto n=std::take_at(&a); std::construct_at(&a,n); int& r=a; return r;}", (74, 0, 0, 0, 0)),
    'ref_formed_vacant_assign': ("mut int a=42; unsafe {auto p=&a; auto n=std::take_at(p); int& r=a; *p=n; return r;}", (20, 3, 2, 1, 12)),
    'ref_formed_vacant_construct': ("mut int a=42; unsafe {auto n=std::take_at(&a); int& r=a; std::construct_at(&a,n); return r;}", (17, 3, 2, 1, 9)),
    'ref_two_cycles': ("mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); auto m=std::take_at(&a); std::construct_at(&a,m); return r;}", (74, 3, 2, 1, 29)),
    'ref_replacement': ("mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); int& s=a; return s;}", (78, 0, 0, 0, 0)),
    'ref_call_stale': (["constexpr int get(int& r) { return r; }", "mut int a=42; unsafe {int& r=a; auto n=std::take_at(&a); std::construct_at(&a,n); return get(r);}"], (42, 3, 2, 1, 18)),
    'ref_call_fresh': (["constexpr int get(int& r) { return r; }", "mut int a=42; unsafe {auto n=std::take_at(&a); std::construct_at(&a,n); return get(a);}"], (75, 0, 0, 0, 0)),
    'ref_param_take': (["constexpr int bump(mut int& r) { unsafe {auto n=std::take_at(&r); std::construct_at(&r,n);} return r; }", "mut int a=42; return bump(a);"], (37, 3, 5, 1, 5)),
    'ptr_take_construct': ("mut int a=42; unsafe {auto p=&a; auto n=std::take_at(&a); std::construct_at(&a,n); return *p;}", (44, 3, 2, 1, 19)),
    'ptr_take_assign': ("mut int a=42; unsafe {auto p=&a; auto n=std::take_at(p); a=n; return *p;}", (25, 3, 2, 1, 16)),
    'ptr_destroy_assign': ("mut int a=42; unsafe {auto p=&a; std::destroy_at(p); a=42; return *p;}", (24, 3, 2, 1, 15)),
    'ptr_formed_vacant_assign': ("mut int a=42; unsafe {auto n=std::take_at(&a); auto p=&a; a=n; return *p;}", (57, 0, 0, 0, 0)),
    'ptr_formed_vacant_construct': ("mut int a=42; unsafe {auto n=std::take_at(&a); auto q=&a; std::construct_at(q,n); return *q;}", (43, 3, 2, 1, 19)),
    'ptr_retaken': ("mut int a=42; unsafe {auto n=std::take_at(&a); auto p=&a; a=n; return a;}", (55, 0, 0, 0, 0)),
    'ptr_default_wide': ("mut int a=65536; unsafe {auto n=std::take_at(&a); std::construct_at(&a); return a+42;}", (66, 0, 0, 0, 0)),
    'ptr_default_negative': ("mut int a=-1; unsafe {std::destroy_at(&a); std::construct_at(&a); return a+42;}", (67, 0, 0, 0, 0)),
    'raw_borrow_stale': ("mut int a=42; int o=8; unsafe {int& r=std::assume_ref(&a,o); auto n=std::take_at(&a); std::construct_at(&a,n); return r;}", (59, 3, 2, 1, 24)),
    'idx_ref_destroy': ("mut int[2] a={1,42}; unsafe {int& r=a[1]; std::destroy_at(&a[1]); return r;}", (36, 3, 2, 4, 15)),
    'idx_ref_destroy_construct': ("mut int[2] a={1,42}; unsafe {int& r=a[1]; std::destroy_at(&a[1]); std::construct_at(&a[1],42); return r;}", (52, 3, 4, 1, 5)),
    'idx_ref_destroy_assign': ("mut int[2] a={1,42}; unsafe {int& r=a[1]; auto p=&a[1]; std::destroy_at(p); *p=42; return r;}", (40, 3, 2, 4, 20)),
    'idx_ref_element_assign': ("mut int[2] a={1,2}; unsafe {int& r=a[1]; auto p=&a[1]; *p=42; return r;}", (72, 0, 0, 0, 0)),
    'idx_sibling_ref': ("mut int[2] a={42,1}; unsafe {int& r=a[0]; std::destroy_at(&a[1]); return r;}", (36, 3, 2, 4, 15)),
    'idx_sibling_ref_construct': ("mut int[2] a={42,1}; unsafe {int& r=a[0]; std::destroy_at(&a[1]); std::construct_at(&a[1],1); return r;}", (52, 3, 4, 1, 5)),
    'idx_ptr_destroy_construct': ("mut int[2] a={1,42}; unsafe {auto p=&a[1]; std::destroy_at(p); std::construct_at(&a[1],42); return *p;}", (44, 3, 4, 1, 5)),
    'idx_whole_ref_destroy': ("mut int[2] a={1,42}; unsafe {int[2]& r=a; std::destroy_at(&a[1]); return r[0]+41;}", (29, 3, 2, 2, 15)),
    'sibling_local_ref': ("mut int a=42; mut int b=1; unsafe {int& r=a; auto n=std::take_at(&b); std::construct_at(&b,n); return r;}", (77, 0, 0, 0, 0)),
    'sibling_local_ptr': ("mut int a=42; mut int b=1; unsafe {auto p=&a; std::destroy_at(&b); b=1; return *p;}", (59, 0, 0, 0, 0)),
    'param_ref_take_caller_read': (["constexpr int take(mut int& r) { unsafe { auto n=std::take_at(&r); return n; } }", "mut int a=42; auto t=take(a); return a;"], (27, 3, 2, 1, 8)),
    'param_ref_cycle_caller_ptr': (["constexpr int cycle(mut int& r) { unsafe { auto n=std::take_at(&r); std::construct_at(&r,n); } return 0; }", "mut int a=42; unsafe { auto p=&a; auto t=cycle(a); return *p; }"], (41, 3, 5, 1, 5)),
    'param_ref_cycle_caller_read': (["constexpr int cycle(mut int& r) { unsafe { auto n=std::take_at(&r); std::construct_at(&r,n); } return 0; }", "mut int a=42; auto t=cycle(a); return a;"], (37, 3, 5, 1, 5)),
    'param_ptr_take_caller_read': (["constexpr int take(mut int* p) { unsafe { auto n=std::take_at(p); return n; } }", "mut int a=42; unsafe { auto t=take(&a); } return a;"], (26, 3, 2, 1, 9)),
    'param_ptr_cycle_caller_ptr': (["constexpr int cycle(mut int* p) { unsafe { auto n=std::take_at(p); std::construct_at(p,n); } return 0; }", "mut int a=42; unsafe { auto q=&a; auto t=cycle(q); return *q; }"], (38, 3, 5, 1, 5)),
    'param_ref_destroy_caller_read': (["constexpr int kill(mut int& r) { unsafe { std::destroy_at(&r); } return 0; }", "mut int a=42; auto t=kill(a); return a;"], (26, 3, 2, 1, 8)),
    'idx_take': ("mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); return a[1];}", (19, 2, 3, 1, 2)),
    'one_field_recv': (["class One { public: mut int x = 0; constexpr One() {} constexpr int grab() mut { unsafe { auto n=std::take_at(&this.x); return n; } } };", "mut One p{}; p.x=42; return p.grab();"], (31, 2, 4, 1, 2)),
    'one_field_nested': (["class In { public: mut int x = 0; constexpr In() {} constexpr int grab() mut { unsafe { auto n=std::take_at(&this.x); return n; } } }; class Out { public: mut In i{}; constexpr Out() {} constexpr int grab() mut { return this.i.grab(); } };", "mut Out p{}; p.i.x=42; return p.grab();"], (56, 2, 5, 1, 2)),
    'one_field_ref': (["class One { public: mut int x = 0; constexpr One() {} constexpr int grab() mut { unsafe { auto n=std::take_at(&this.x); return n; } } };\nconstexpr int pull(mut int& r) { unsafe { auto n=std::take_at(&r); return n; } }", "mut One p{}; p.x=42; return pull(p.x);"], (38, 2, 4, 1, 2)),
    'rel_whole': ("mut int a=0; mut int b=42; unsafe { std::destroy_at(&a); std::relocate_at(&a, &b); std::construct_at(&b, 1); } return a;", (87, 0, 0, 0, 0)),
    'rel_occupied': ("mut int a=1; mut int b=42; unsafe { std::relocate_at(&a, &b); } return a;", (21, 5, 3, 1, 3)),
    'rel_vacant_src': ("mut int a=0; mut int b=42; unsafe { std::destroy_at(&a); std::destroy_at(&b); std::relocate_at(&a, &b); } return a;", (41, 5, 4, 1, 3)),
    'rel_same': ("mut int a=42; unsafe { std::destroy_at(&a); std::relocate_at(&a, &a); std::construct_at(&a, 42); } return a;", (28, 5, 4, 1, 3)),
    'rel_element': ("mut int[2] xs={1,42}; mut int b=0; unsafe { std::destroy_at(&b); std::relocate_at(&b, &xs[1]); } return b;", (38, 2, 4, 1, 3)),
    'rel_range_element': ("mut int[2] a = {1, 2}; mut int[2] b = {10, 40}; unsafe { std::destroy_at(&a[0]); std::relocate_range_at(&a[0], &b[0], 2u64); } return a[0];", (53, 2, 4, 1, 4)),
    'rel_same_live': ("mut int a=42; unsafe { std::relocate_at(&a, &a); } return a;", (18, 5, 3, 1, 3)),
    'record_construct': (["struct P { mut int x; mut int y; constexpr P(int a, int b) : x(a), y(b) {} };", "mut P s{1,41}; unsafe { std::destroy_at(&s); std::construct_at(&s, P(2,40)); } return s.x+s.y;"], (127, 0, 0, 0, 0)),
    'record_take': (["struct P { mut int x; mut int y; constexpr P(int a, int b) : x(a), y(b) {} };", "mut P s{1,41}; unsafe { auto n=std::take_at(&s); std::construct_at(&s,n); return s.x+s.y; }"], (108, 0, 0, 0, 0)),
    'field_rw': (["class Pair { public: mut int x = 0; mut int y = 0; constexpr Pair() {} };", "mut Pair s{}; s.y=2; unsafe { auto p=&s.x; *p=40; return *p + s.y; }"], (83, 0, 0, 0, 0)),
    'rel_field': (["class Pair { public: mut int x = 0; mut int y = 0; constexpr Pair() {} };", "mut Pair a{}; mut Pair b{}; a.y=2; b.x=10; b.y=40; unsafe { std::destroy_at(&a.x); std::relocate_at(&a.x, &b.x); } return a.x*100+a.y;"], (85, 2, 4, 1, 3)),
    'rel_stale_src': ("mut int a = 42; mut int b = 1; unsafe { mut int* p = &a; std::destroy_at(&a); std::construct_at(&a, 40); std::destroy_at(&b); std::relocate_at(&b, p); std::construct_at(&a, 2); } return a + b;", (125, 0, 0, 0, 0)),
    'rel_stale_dst': ("mut int a = 42; mut int b = 1; unsafe { mut int* q = &b; std::destroy_at(&b); std::construct_at(&b, 3); std::destroy_at(&b); std::relocate_at(q, &a); std::construct_at(&a, 0); } return a + b;", (125, 0, 0, 0, 0)),
    'rel_stale_dst_read': ("mut int a = 42; mut int b = 1; unsafe { mut int* q = &b; std::destroy_at(q); std::relocate_at(q, &a); std::construct_at(&a, 0); return *q + a; }", (60, 3, 2, 1, 27)),
    'rel_heap_to_local': (["import std.vector;", "mut std::vector<int> v{}; v.push_back(42); v.push_back(7); mut int b = 0; unsafe { mut int* p = &v[0]; std::destroy_at(&b); std::relocate_at(&b, p); std::construct_at(p, 1); return b + v[0] - 1; }"], (6262, 0, 0, 0, 0)),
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
    for budget in (expected[0] - 1, expected[0]):
        trace = parity(name, offset(name) + budget)[0]
        # A failure detected on its last charged step needs exactly that
        # budget; anything less stops at the budget instead.
        if expected[1]:
            assert trace == expected if budget == expected[0] else trace[1] == 4, (name, budget, trace)
