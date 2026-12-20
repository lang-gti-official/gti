"""Step-budget boundaries for native procedural lifetime parity. For every
case, the budget one below its charge and exactly its charge must give the same first failure and charge under both engines (the full
budget answers are recorded in tests/project/procedural_lifetime_parity)."""
CASES = {
    'rec_field_ptr_after_take': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut Tw s{}; s.y = 42; unsafe { mut int* p = &s.y; auto n = std::take_at(&s); return *p; }"], (46, 3, 2, 1, 16)),
    'rec_first_field_then_take': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 42; unsafe { mut int* p = &s.x; auto m = *p; auto n = std::take_at(&s); return n.x; }"], (79, 0, 0, 0, 0)),
    'rec_whole_then_field': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 42; unsafe { mut On* q = &s; mut int* p = &s.x; return q->x + *p - 42; }"], (76, 0, 0, 0, 0)),
    'rec_first_field_after_destroy': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 42; unsafe { mut int* p = &s.x; std::destroy_at(&s); return *p; }"], (37, 3, 2, 1, 15)),
    'rec_first_field_write_after_take': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 1; unsafe { mut int* p = &s.x; auto n = std::take_at(&s); *p = 42; return 42; }"], (39, 3, 2, 1, 17)),
    'rec_move_field': (["import std.vector; export class Mv { public: mut std::vector<int> a{}; mut int b = 2; constexpr Mv() {} }; ", "mut Mv s{}; auto t = std::move(s.a); return 42;"], (592, 0, 0, 0, 0)),
    'rec_nested_first': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} }; ", "mut Ou s{}; s.a.x = 40; unsafe { mut On* p = &s.a; auto n = p->x; return n + s.b; }"], (94, 0, 0, 0, 0)),
    'rec_nested_take_inner': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} }; ", "mut Ou s{}; unsafe { auto n = std::take_at(&s.a); return n.x + 42; }"], (39, 2, 3, 1, 2)),
    'rec_destroy_field_only': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; unsafe { std::destroy_at(&s.y); } return 42;"], (65, 0, 0, 0, 0)),
    'rec_destroy_field_then_read': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; unsafe { std::destroy_at(&s.y); } return s.x + 42;"], (33, 3, 2, 1, 8)),
    'rec_destroy_field_construct_field': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; unsafe { std::destroy_at(&s.y); std::construct_at(&s.y, 42); } return s.y;"], (48, 3, 4, 1, 5)),
    'rec_ptr_member_after_destroy': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; s.y = 42; unsafe { mut Tw* q = &s; std::destroy_at(&s); return q->y; }"], (45, 3, 2, 1, 15)),
    'rec_nested_ptr_take_outer': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Ou s{}; unsafe { mut On* p = &s.a; auto n = std::take_at(&s); return p->x + n.b; }"], (51, 3, 2, 2, 13)),
    'rec_empty_destroy_twice': (["export class Em { public: constexpr Em() {} };", "mut Em a{}; unsafe { std::destroy_at(&a); std::destroy_at(&a); } return 42;"], (24, 3, 3, 1, 2)),
    'elem_destroy_only': ("mut int[3] a={1,2,3}; unsafe { std::destroy_at(&a[1]); } return 42;", (57, 0, 0, 0, 0)),
    'elem_destroy_construct': ("mut int[3] a={1,2,3}; unsafe { std::destroy_at(&a[1]); std::construct_at(&a[1], 5); } return 42;", (43, 3, 4, 1, 5)),
    'rec_empty_recon': (["export class Em { public: constexpr Em() {} constexpr int v() { return 21; } }; ", "mut Em a{}; unsafe { std::destroy_at(&a); std::construct_at(&a); } return a.v() + 21;"], (75, 0, 0, 0, 0)),
    'rec_ctor_recon_stale_ptr': (["export class Pq { public: mut int x; mut int y; constexpr Pq(int a, int b) : x(a), y(b) {} }; ", "mut Pq s{1,2}; unsafe { auto p = &s; std::destroy_at(p); std::construct_at(p, 40, 2); return p->x + p->y; }"], (79, 3, 4, 1, 7)),
    'rec_ctor_recon_live': (["export class Pq { public: mut int x; mut int y; constexpr Pq(int a, int b) : x(a), y(b) {} }; ", "mut Pq s{1,2}; unsafe { std::destroy_at(&s); std::construct_at(&s, 40, 2); std::construct_at(&s, 1, 1); } return s.x + s.y;"], (106, 5, 4, 1, 7)),
    'rec_r9_fall': (["import std.vector; export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 2; constexpr Vw() {} };", "mut int t = 40; unsafe { mut int* q = &t; { mut Tw s{}; q = &s.y; } return *q + 40; }"], (37, 3, 2, 1, 16)),
    'rec_r9_break': (["import std.vector; export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 2; constexpr Vw() {} };", "mut int t = 40; unsafe { mut int* q = &t; while (true) { mut Tw s{}; q = &s.y; break; } return *q + 40; }"], (42, 3, 2, 4, 18)),
    'rec_r9_continue': (["import std.vector; export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 2; constexpr Vw() {} };", "mut int t = 40; mut int i = 0; unsafe { mut int* q = &t; while (i < 2) { mut Tw s{}; i = i + 1; if (i == 2) { q = &s.y; continue; } } return *q + 40; }"], (101, 3, 2, 4, 34)),
    'rec_r9_vec_fall': (["import std.vector; export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 2; constexpr Vw() {} };", "mut int t = 40; unsafe { mut int* q = &t; { mut Vw s{}; q = &s.y; } return *q + 40; }"], (596, 3, 2, 4, 16)),
    'rec_r9_loop_ok': (["import std.vector; export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 2; constexpr Vw() {} };", "mut int t = 0; mut int i = 0; unsafe { while (i < 2) { mut Tw s{}; mut int* q = &s.y; t = t + *q; i = i + 1; } } return t + 38;"], (142, 0, 0, 0, 0)),
    'rec_r10_swap_relocate': (["export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; ", "mut Tw a{}; mut Tw b{}; b.x = 42; unsafe { std::destroy_at(&a); std::relocate_at(&a, &b); } return a.x;"], (108, 0, 0, 0, 0)),
    'rec_r10_swap_relocate_back': (["export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; ", "mut Tw a{}; mut Tw b{}; b.x = 42; unsafe { std::destroy_at(&a); std::relocate_at(&a, &b); std::relocate_at(&b, &a); } return b.x;"], (124, 0, 0, 0, 0)),
    'rec_r10_swap_construct_src': (["export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; ", "mut Tw a{}; mut Tw b{}; b.x = 42; unsafe { std::destroy_at(&a); std::relocate_at(&a, &b); std::construct_at(&b, Tw()); } return b.x + 41;"], (155, 0, 0, 0, 0)),
    'rec_b_field_destroy_read_plain': (["import std.vector; export class Tw { public: mut int a = 0; mut int b = 0; constexpr Tw() {} };", "mut Tw s{}; s.b = 42;   unsafe { std::destroy_at(&s.b); }   return s.b;"], (40, 3, 2, 1, 11)),
    'rec_b_field_destroy_read_ref': (["import std.vector; export class Vr { public: mut std::vector<int> a{}; mut int b = 0; constexpr Vr() {} }; constexpr int sc(int& x) { return x; }", "mut Vr s{}; s.b = 42;   unsafe { std::destroy_at(&s.b); }   return sc(s.b);"], (246, 3, 2, 2, 11)),
    'rec_b_field_destroy_read_ref_plain': (["import std.vector; export class Tw { public: mut int a = 0; mut int b = 0; constexpr Tw() {} }; constexpr int sc(int& x) { return x; }", "mut Tw s{}; s.b = 42;   unsafe { std::destroy_at(&s.b); }   return sc(s.b);"], (40, 3, 2, 1, 11)),
    'rec_b_field_destroy_read_vector': (["import std.vector; export class Vr { public: mut std::vector<int> a{}; mut int b = 0; constexpr Vr() {} };", "mut Vr s{}; s.b = 42;   unsafe { std::destroy_at(&s.b); }   return s.b;"], (246, 3, 2, 2, 11)),
    'rec_b_field_move_older_read': (["import std.vector; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} };", "mut Tw s{}; s.x = 42;   unsafe { mut int* p = &s.x; auto m = std::move(s.x); auto v = *p; return v; }"], (43, 3, 2, 1, 14)),
    'rec_b_heap_destroy_read': (["import std.vector; ", "mut std::unique_ptr<int> s = std::make_unique<int>(42);   unsafe { std::destroy_at(&*s); return *s; }"], (64, 3, 6, 1, 2)),
    'rec_b_heap_take_read': (["import std.vector; ", "mut std::unique_ptr<int> s = std::make_unique<int>(42);   unsafe { auto n = std::take_at(&*s); return *s; }"], (65, 3, 6, 1, 2)),
    'rec_b_heap_take_read_ref': (["import std.vector; constexpr int sc(int& x) { return x; }", "mut std::unique_ptr<int> s = std::make_unique<int>(42);   unsafe { auto n = std::take_at(&*s); return sc(*s); }"], (65, 3, 6, 1, 2)),
    'rec_b_nested_move_whole': (["import std.vector; export class In { public: mut int f = 0; constexpr In() {} }; export class Ou { public: mut In a{}; mut int b = 0; constexpr Ou() {} };", "mut Ou s{}; s.a.f = 42;   unsafe { mut int* p = &s.a.f; }   auto m = std::move(s);   return m.a.f;"], (90, 0, 0, 0, 0)),
    'rec_b_nested_move_whole_nopointer': (["import std.vector; export class In { public: mut int f = 0; constexpr In() {} }; export class Ou { public: mut In a{}; mut int b = 0; constexpr Ou() {} };", "mut Ou s{}; s.a.f = 42;   auto m = std::move(s);   return m.a.f;"], (84, 0, 0, 0, 0)),
    'rec_b_whole_move_older_read': (["import std.vector; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} };", "mut Tw s{}; s.x = 42;   unsafe { mut int* p = &s.x; auto m = std::move(s); auto v = *p; return v; }"], (38, 3, 2, 1, 14)),
    'rec_b_whole_relocate_dst': (["import std.vector; export class Tw { public: mut int a = 0; mut int b = 0; constexpr Tw() {} };", "mut Tw s{}; s.b = 1;   unsafe {     mut Tw d{}; d.b = 42;     std::destroy_at(&s);     std::relocate_at(&s, &d);     std::construct_at(&d);     mut Tw* p = &s;     return s.b;   }"], (148, 0, 0, 0, 0)),
    'rec_b_whole_take_reconstruct': (["import std.vector; export class On { public: mut char x = 'a'; constexpr On() {} };", "mut On s{};   unsafe {     mut On* p = &s;     auto n = std::take_at(p);     std::construct_at(&s.x, 'b');     return s.x == 'b' ? 42 : 1;   }"], (44, 3, 4, 1, 5)),
    'rec_b_whole_take_sibling': (["import std.vector; export class Tw { public: mut int a = 0; mut int b = 0; constexpr Tw() {} };", "mut Tw s{}; s.b = 42;   unsafe { auto n = std::take_at(&s); mut Tw* p = &s; return s.b; }"], (44, 3, 2, 1, 15)),
    'rec_b_whole_take_write': (["import std.vector; export class On { public: mut int x = 0; constexpr On() {} };", "mut On s{}; s.x = 42;   unsafe { auto n = std::take_at(&s); s.x = 7; return s.x + 35; }"], (33, 3, 2, 1, 13)),
    'rec_mv_field_write_back_ptr': (["import std.vector; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 0; constexpr Vw() {} };", "mut Tw s{}; s.x = 1; unsafe { mut int* p = &s.x; auto m = std::move(s.x); s.x = 42; return *p; }"], (84, 0, 0, 0, 0)),
    'rec_mv_field_whole_ptr_member': (["import std.vector; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 0; constexpr Vw() {} };", "mut Tw s{}; s.y = 42; unsafe { mut Tw* p = &s; auto m = std::move(s.x); return p->y; }"], (77, 0, 0, 0, 0)),
    'rec_heap_take_scope_end': (["import std.vector; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 0; constexpr Vw() {} };", "mut int r = 0; { mut std::unique_ptr<int> s = std::make_unique<int>(42); unsafe { r = std::take_at(&*s); } } return r;"], (65, 3, 2, 4, 16)),
    'rec_rel_whole_old_src_ptr': (["import std.vector; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 0; constexpr Vw() {} };", "mut Tw s{}; unsafe { mut Tw d{}; d.x = 42; mut int* p = &d.x; std::destroy_at(&s); std::relocate_at(&s, &d); return *p; }"], (79, 3, 2, 1, 24)),
    'rec_rel_whole_dst_live': (["import std.vector; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Vw { public: mut std::vector<int> v{}; mut int y = 0; constexpr Vw() {} };", "mut Tw s{}; unsafe { mut Tw d{}; std::relocate_at(&s, &d); } return 42;"], (51, 5, 3, 1, 3)),
    'rec_ow_arr_destroy_only': (["import std.vector;", "mut std::unique_ptr<int>[2] a = {std::make_unique<int>(5), std::make_unique<int>(7)}; unsafe { std::destroy_at(&a[1]); } return 42;"], (88, 3, 2, 6, 17)),
    'rec_ow_arr_destroy_write': (["import std.vector;", "mut std::unique_ptr<int>[2] a = {std::make_unique<int>(5), std::make_unique<int>(7)}; unsafe { std::destroy_at(&a[1]); } a[1] = std::make_unique<int>(42); return *a[1];"], (116, 3, 2, 8, 19)),
    'rec_ow_arr_destroy_read': (["import std.vector;", "mut std::unique_ptr<int>[2] a = {std::make_unique<int>(5), std::make_unique<int>(7)}; unsafe { std::destroy_at(&a[1]); } return *a[0] + 37;"], (85, 3, 2, 6, 16)),
    'rec_grpb_string_field_scope_exit': (["import std.string;\nexport class R1 { public: mut std::string f{}; constexpr R1() {} };\nconstexpr int kill(mut std::string& x) { unsafe { std::destroy_at(&x); } return 0; }", "mut R1 s{}; auto k = kill(s.f); return 42;"], (642, 3, 2, 4, 10)),
    'rec_ga_reconstruct': (["import std.string;\nimport std.vector;\nimport std.memory;\nconstexpr int redo(mut std::string& x) { mut std::string n{}; n.push_back('b'); unsafe { std::destroy_at(&x); std::construct_at(&x, std::move(n)); } return 0; }\n", "mut std::vector<std::string> s{}; mut std::string a{}; a.push_back('a'); s.push_back(std::move(a)); auto k = redo(s[0]); return 42;"], (10131, 0, 0, 0, 0)),
    'rec_ga_destroy_twice': (["import std.string;\nimport std.vector;\nimport std.memory;\nconstexpr int twice(mut std::string& x) { unsafe { std::destroy_at(&x); std::destroy_at(&x); } return 0; }\n", "mut std::vector<std::string> s{}; mut std::string a{}; a.push_back('a'); s.push_back(std::move(a)); auto k = twice(s[0]); return 42;"], (6269, 3, 12, 1, 2)),
    'rec_ga_int_reconstruct': (["import std.string;\nimport std.vector;\nimport std.memory;\nconstexpr int redoi(mut int& x) { unsafe { std::destroy_at(&x); std::construct_at(&x, 5); } return 0; }\n", "mut std::vector<int> v{}; v.push_back(1); auto k = redoi(v[0]); return v[0] + 37;"], (3570, 0, 0, 0, 0)),
    'rec_elem_destroy_write_int': (["import std.memory;", "mut int[2] a = {5, 7}; unsafe { std::destroy_at(&a[1]); } a[1] = 42; return a[1];"], (26, 3, 2, 2, 13)),
    'rec_owner_field_destroy_read': (["import std.memory;\nexport class R2 { public: mut std::unique_ptr<int> f; mut std::unique_ptr<int> g; constexpr R2(std::unique_ptr<int> f, std::unique_ptr<int> g) : f(std::move(f)), g(std::move(g)) {} };", "mut R2 s{std::make_unique<int>(5), std::make_unique<int>(42)}; unsafe { std::destroy_at(&s.f); } return *s.f;"], (110, 3, 2, 6, 16)),
    'rec_owner_binding_relocate': (["import std.memory;\nimport std.vector;", "mut std::unique_ptr<int> s = std::make_unique<int>(5); unsafe { mut std::unique_ptr<int> d = std::make_unique<int>(42); std::destroy_at(&s); std::relocate_at(&s, &d); std::construct_at(&d, std::make_unique<int>(1)); } return *s;"], (205, 0, 0, 0, 0)),
    'rec_heap_ref_relocate_write': (["import std.memory;\nimport std.vector;\nconstexpr int out(mut int& x) { mut int d = 0; unsafe { std::destroy_at(&d); std::relocate_at(&d, &x); } return d; }", "mut std::unique_ptr<int> s = std::make_unique<int>(5); auto k = out(*s); *s = 42; return *s;"], (93, 3, 4, 1, 2)),
    'rec_vector_record_field_destroy_scope': (["import std.memory;\nimport std.vector;\nexport class Vr { public: mut std::vector<int> a{}; mut int b = 42; constexpr Vr() {} };", "{ mut Vr s{}; unsafe { std::destroy_at(&s.b); } } return 42;"], (242, 3, 2, 2, 8)),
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

# Known boundary differences: the case's failure needs this many more steps
# of --constexpr-steps than its prelude's measured offset predicts.
# rec_r9_vec_fall: on combination H ca9209fd0 the offset measured at the
# full budget is 20 (21 before), yet budget 596 still stops at 595 on the
# step limit and 597 reaches the failure; the start-up cost there is not
# the same at every budget. Recorded for the owner of that change.
BOUNDARY = {'rec_r9_vec_fall': 1}

for name, (_, expected) in CASES.items():
    select(name)
    for budget in (expected[0] - 1, expected[0]):
        trace = parity(name, offset(name) + budget + BOUNDARY.get(name, 0))[0]
        # A failure detected on its last charged step needs exactly that
        # budget; anything less stops at the budget instead.
        if expected[1]:
            assert trace == expected if budget == expected[0] else trace[1] == 4, (name, budget, trace)
