"""Budget boundaries inside multi-step charges, both engines.

A small program per kind of charge larger than one step (a place path, a
store, a store through a payload binding, an aggregate, text, a call).
Pass 1 runs the interpreter at every budget k and keeps the k where the
reported steps differ from k (the budget ran out inside a charge). Pass 2
compiles both engines at each such k and k +- 1 and compares the whole
tuple and the diagnostics. Every point is reported, not just the first.

    python3 charge_sweep.py --gti GTI --out DIR [--full]

--full compares both engines at every k instead (slow; for new programs).
"""
import argparse, concurrent.futures, json, os, re, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).parent))
import lifetimes as L  # noqa: E402
import charge_shards as S  # noqa: E402
import step_trace as ST  # noqa: E402

# Rulings for whole programs, by name: rulings.json "charges".
RULINGS = json.loads((Path(__file__).parent / "rulings.json").read_text()).get("charges", {})


def check_ruling(a, name, n, unit, where, log, base) -> tuple[bool, str]:
    """A known-moved-from program: the interpreter stops exactly where the
    ruling says, native completes twice alike, and the ordinary program
    gives the ruled value."""
    ru = RULINGS[name]
    if ru["require"] not in ("known-moved-from", "known-provenance-loan-after-move"):
        return False, f"unknown requirement {ru['require']}"
    if list(base.get("exec") or []) != ru["interpreter_stop"]:
        return False, f"interpreter {base.get('exec')} != ruled {ru['interpreter_stop']}"
    if "interpreter_diag" in ru and list(base.get("diag") or []) != ru["interpreter_diag"]:
        # R5 (verifier V11): the pinned message too.
        return False, f"interpreter diagnostics {base.get('diag')} != ruled {ru['interpreter_diag']}"
    nat = []
    for _ in range(2):
        rc, e = L.compile_unit(a.gti, where, "aot", None, False, log)
        if why := L.not_run(L.outcome(L.parse(e, unit).get(n), rc, e), engine="aot"):
            return False, f"native not run: {why}"
        nat.append(L.parse(e, unit).get(n, {}).get("exec"))
    if not nat[0] or nat[0][1] != 0 or list(nat[0]) != list(nat[1] or []):
        return False, f"native {nat}"
    run = where / "ordinary"
    run.mkdir(exist_ok=True)
    (run / "library.gti").write_text((where / "library.gti").read_text())
    (run / "main.gti").write_text(f'import "library.gti";\nimport std.io;\n'
                                  f'int main() {{\n  std::println(r_{n}());\n  return 0;\n}}\n')
    p = subprocess.run([str(a.gti), "--progress=never", "main.gti", "-o", "p"],
                       cwd=run, capture_output=True, text=True)
    out = subprocess.run([str(run / "p")], capture_output=True, text=True).stdout.strip() \
        if p.returncode == 0 else None
    if out != str(ru["value"]):
        return False, f"ordinary value {out} != ruled {ru['value']}"
    return True, f"native {nat[0]} twice, ordinary value {out}"

# Destructors that write fields (A's decoder-refusal shapes A and C). Each
# class's destructor runs on a cleanup path the macro never projects into.
DT_F = ["export class Df { public: mut int x = 1; constexpr Df() {} constexpr Df(int k) : x(k) {} ~Df() { this.x = 0; } };"]
DT_F3 = ["export class Df3 { public: mut int x = 1; mut int y = 2; mut int z = 3; constexpr Df3() {} constexpr Df3(int k) : x(k) {} ~Df3() { this.x = 0; } };"]
DT_W2 = ["export class Dw { public: mut int x = 1; mut int y = 2; constexpr Dw() {} constexpr Dw(int k) : x(k) {} ~Dw() { this.x = 0; this.y = 0; } };"]
# No inherited-destructor case: a class with a base cannot have a constexpr
# constructor (GTI-S2057 'no base'), and without one it has no default
# constructor (GTI-S2012), so a macro cannot construct one.
def _dt_pay(c, n, tag):
    fields = ", ".join(f"{c} p{i}" for i in range(n))
    return f"export enum De{tag} {{ none, a({fields}) }};"
DTOR = {
    "dtA_pay1": (DT_F + [_dt_pay("Df", 1, "1")], "mut De1 e = De1::a(Df()); return 1;"),
    "dtA_pay2": (DT_F + [_dt_pay("Df", 2, "2")], "mut De2 e = De2::a(Df(), Df()); return 1;"),
    "dtA_pay3": (DT_F + [_dt_pay("Df", 3, "3")], "mut De3 e = De3::a(Df(), Df(), Df()); return 1;"),
    "dtA_pay5": (DT_F + [_dt_pay("Df", 5, "5")], "mut De5 e = De5::a(Df(), Df(), Df(), Df(), Df()); return 1;"),
    "dtA_pay3_f3": (DT_F3 + [_dt_pay("Df3", 3, "F")], "mut DeF e = DeF::a(Df3(), Df3(), Df3()); return 1;"),
    "dtA_pay3_w2": (DT_W2 + [_dt_pay("Dw", 3, "W")], "mut DeW e = DeW::a(Dw(), Dw(), Dw()); return 1;"),
    "dtA_arr_local": (DT_F, "mut Df[2][2] a = {{Df(), Df()}, {Df(), Df()}}; return 1;"),
    "dtA_arr_class": (DT_F + ["export class Dk { public: mut Df[2][2] fs = {{Df(), Df()}, {Df(), Df()}}; constexpr Dk() {} };"],
                      "mut Dk k{}; return 1;"),
    "dtA_enum_arr_class": (DT_F + [_dt_pay("Df", 3, "3"),
                           "export class Dke { public: mut De3[2] es = {De3::a(Df(), Df(), Df()), De3::none}; constexpr Dke() {} };"],
                           "mut Dke k{}; return 1;"),
    "dtA_moved": (DT_F + [_dt_pay("Df", 3, "3")],
                  "mut De3 e = De3::a(Df(), Df(), Df(2)); switch (std::move(e)) { case De3::none: return 0; case De3::a(p0, p1, p2): return p0.x + p1.x + p2.x; }"),
    "dtA_moved_one": (DT_F + [_dt_pay("Df", 3, "3")],
                      "mut De3 e = De3::a(Df(), Df(), Df(2)); switch (std::move(e)) { case De3::none: return 0; case De3::a(p0, p1, p2): { auto t = std::move(p2); return t.x; } }"),
    "dtC_field": (DT_F + ["export class Dh { public: mut Df f = Df(1); constexpr Dh() {} };"],
                  "mut Dh h{}; h.f = Df(2); return h.f.x;"),
    "dtC_field_twice": (DT_F + ["export class Dh { public: mut Df f = Df(1); constexpr Dh() {} };"],
                        "mut Dh h{}; h.f = Df(2); h.f = Df(3); return h.f.x;"),
    "dtC_field_f3": (DT_F3 + ["export class Dh3 { public: mut Df3 f = Df3(1); constexpr Dh3() {} };"],
                     "mut Dh3 h{}; h.f = Df3(2); return h.f.x + h.f.z;"),
    "dtC_field_w2": (DT_W2 + ["export class Dhw { public: mut Dw f = Dw(1); constexpr Dhw() {} };"],
                     "mut Dhw h{}; h.f = Dw(2); return h.f.x + h.f.y;"),
    "dtC_nested": (DT_F + ["export class Dh { public: mut Df f = Df(1); constexpr Dh() {} };",
                           "export class Dh2 { public: mut int k = 5; mut Dh h{}; constexpr Dh2() {} };"],
                   "mut Dh2 g{}; g.h.f = Df(2); return g.h.f.x + g.k;"),
    "dtC_elem": (DT_F + ["export class Dha { public: mut Df[2] fs = {Df(1), Df(1)}; constexpr Dha() {} };"],
                 "mut Dha h{}; h.fs[1] = Df(2); return h.fs[1].x + h.fs[0].x;"),
    "dtC_local": (DT_F, "mut Df f = Df(1); f = Df(2); return f.x;"),
    "dtC_enum_field": (DT_F + [_dt_pay("Df", 3, "3"), "export class Dhe { public: mut De3 e = De3::none; constexpr Dhe() {} };"],
                       "mut Dhe h{}; h.e = De3::a(Df(), Df(), Df(2)); return 1;"),
}

PROGRAMS = {
    # A read through a three-level place path.
    "path": (["export class Cp0 { public: mut int v = 1; mut int[3] e = {2, 3, 4}; constexpr Cp0() {} };",
              "export class Cp1 { public: mut Cp0 f{}; mut Cp0[2] o = {Cp0(), Cp0()}; constexpr Cp1() {} };"],
             "mut Cp1 s{}; mut int r = 0; r = r + s.o[1].e[2]; r = r + s.f.e[1]; return r;"),
    # Stores to fields, elements and whole records.
    "store": (["export class Cs { public: mut int a = 1; mut int[3] e = {1, 2, 3}; constexpr Cs() {} };"],
              "mut Cs s{}; s.a = 5; s.e[2] = 7; s = Cs(); s.e[1] += 4; return s.a + s.e[1];"),
    # A store through a payload binding (N4's program).
    "payload": (["export enum Cb { none, one(bool a), two(bool a, bool b) };",
                 "constexpr void cbw(mut Cb& p) { switch (p) { case Cb::one(mut auto& f_): { f_ = false; break; } default: { break; } } }",
                 "constexpr int cbr(Cb& p) { switch (p) { case Cb::one(auto& a): return a ? 1 : 2; default: return 0; } }",
                 "export enum Cn { none, has(int k, int[2] w) };",
                 "constexpr void cnw(mut Cn& p) { switch (p) { case Cn::has(auto& k, mut auto& w): { w[1] = 6 + k; w[0] = 5; break; } default: { break; } } }"],
                "mut Cb p = Cb::one(true); cbw(p); mut Cn q = Cn::has(1, {2, 3}); cnw(q); return cbr(p);"),
    # Aggregates built, copied and compared.
    "aggregate": (["export class Ca { public: mut int a; mut int[4] e; constexpr Ca(int x) : a(x), e({x, x, x, x}) {} };"],
                  "mut Ca x = Ca(3); Ca y = x; mut int[4] z = y.e; z[0] = 9; mut Ca[2] w = {x, y}; return w[1].a + z[0] + (x.e[2] == y.e[2] ? 1 : 0);"),
    # Text: string building, views, compares.
    "text": ([],
             "mut std::string s{\"ab\"}; s.append(\"cd\"); std::string_view v = s.view(); mut int r = int(v.size()); if (v == \"abcd\") { r = r + 10; } s.push_back('e'); return r + int(s.size());"),
    # The bindref program N4 was found in (a store through a `mut auto&`
    # payload binding in a four-variant enum), and the same store with
    # three variants.
    "payload_n4": (["export enum Bk { none, one(bool a), two(bool a, bool b), tri(bool x, bool y, bool z) };",
                    "constexpr int sc_b(bool& x) { return x ? 1 : 2; }",
                    "constexpr int rdk(Bk& p) { switch (p) { case Bk::none: return 1; case Bk::one(auto& a): return sc_b(a) + 7; case Bk::two(auto& a, auto& b): return sc_b(a) * 10 + sc_b(b) + 50; case Bk::tri(auto& x, auto& y, auto& z): return sc_b(x) * 100 + sc_b(y) * 10 + sc_b(z); } }",
                    "constexpr void bwk(mut Bk& p) { switch (p) { case Bk::one(mut auto& f_): { f_ = false; break; } default: { break; } } }"],
                   "mut int r = 0; mut Bk p = Bk::one(true); bwk(p); r = r + rdk(p); return r;"),
    "payload_3v": (["export enum B3 { none, one(bool a), two(bool a, bool b) };",
                    "constexpr int rd3(B3& p) { switch (p) { case B3::one(auto& a): return a ? 1 : 2; default: return 0; } }",
                    "constexpr void bw3(mut B3& p) { switch (p) { case B3::one(mut auto& f_): { f_ = false; break; } default: { break; } } }"],
                   "mut int r = 0; mut B3 p = B3::one(true); bw3(p); r = r + rd3(p); return r;"),
    # Small text programs, one charge each: construct, append within and
    # past the capacity, copy, compare, a view, a move, a store through a
    # payload binding (what the 28,706-step bindref string program repeats).
    "text_construct": ([], "std::string s{\"abc\"}; std::string t = std::string(\"\"); return int(s.size()) + int(t.size());"),
    "text_append_in": ([], "mut std::string s{\"ab\"}; s.append(\"c\"); s.push_back('d'); return int(s.size());"),
    "text_append_grow": ([], "mut std::string s{\"ab\"}; mut int i = 0; while (i < 40) { s.push_back('x'); i = i + 1; } s.append(\"0123456789012345678901234567890123456789\"); return int(s.size());"),
    "text_copy": ([], "std::string s{\"abcdefghijklmnopqrstuvwxyz\"}; mut std::string t = s.clone(); t.push_back('!'); std::string u = t.clone(); return int(u.size()) + int(s.size());"),
    "text_compare": ([], "std::string s{\"abc\"}; std::string t{\"abd\"}; mut int r = 0; if (s == t) { r = r + 1; } if (s != t) { r = r + 2; } if (s < t) { r = r + 4; } if (s.view() == \"abc\") { r = r + 8; } return r;"),
    "text_view": ([], "std::string s{\"hello world\"}; std::string_view v = s.view(); std::string_view w = v.substr(6u64, 5u64); mut int r = int(w.size()); if (w == \"world\") { r = r + 10; } return r + int(uint8_t(w[0u64]));"),
    "text_move": ([], "mut std::string s{\"abcdefghijklmnopqrstuvwxyz\"}; std::string t = std::move(s); s = std::string(\"q\"); return int(t.size()) * 10 + int(s.size());"),
    "text_bind": (["export enum Tb { none, one(std::string a) };",
                   "constexpr void tw(mut std::string& x) { x = std::string(\"xyz\"); }",
                   "constexpr void tbw(mut Tb& p) { switch (p) { case Tb::one(mut auto& f_): { tw(f_); break; } default: { break; } } }",
                   "constexpr int tbr(Tb& p) { switch (p) { case Tb::none: return 1; case Tb::one(auto& a): return int(a.size()); } }"],
                  "mut Tb p = Tb::one(std::string(\"ab\")); tbw(p); return tbr(p);"),
    # Calls with arguments and results of several sizes.
    "call": (["export class Cc { public: mut int a = 1; mut int[3] e = {1, 2, 3}; constexpr Cc() {} };",
              "constexpr Cc cc1(Cc x, int k) { mut Cc y = x; y.a = k; return y; }",
              "constexpr int cc2(Cc& x, mut Cc& y, int[3] z) { y.a = x.a + z[1]; return y.a; }"],
             "mut Cc a{}; mut Cc b = cc1(a, 4); mut int[3] z = {7, 8, 9}; return cc2(a, b, z) + cc1(b, 2).a;"),
}
PROGRAMS.update(DTOR)
# Agent A's N3/N4 parity programs (tests/slow/project/procedural_ordinary_parity,
# commit 8808d06c0), each swept at every budget here too.
SW = {k: (v["decls"], v["body"]) for k, v in json.loads(
    (Path(__file__).parent / "sw_cases.json").read_text()).items()}
PROGRAMS.update(SW)

# Reference-field axis (coordinator, after A's two bugs at the constructor
# entry charge of a stored `mut T&` field that is not first in the layout,
# and an ICE at budgets 29-31): reference field first / middle / last; one,
# two or three reference fields; beside a field with cleanup; a class nested
# in a class; read-only vs mutable; publication at entry vs a later write
# through the field in the constructor body.
_RS = "import std.string;"
REF = {
    "rf_first": (["export class Rf { mut int& r; int k; int m; public: constexpr Rf(mut int& x) : r(x), k(1), m(2) {} constexpr int get() mut { r = r + k; return r + m; } };"],
                 "mut int a = 5; mut Rf h = Rf(a); int v = h.get(); return v + a;"),
    "rf_mid": (["export class Rm { int k; mut int& r; int m; public: constexpr Rm(mut int& x) : k(1), r(x), m(2) {} constexpr int get() mut { r = r + k; return r + m; } };"],
               "mut int a = 5; mut Rm h = Rm(a); int v = h.get(); return v + a;"),
    "rf_last": (["export class Rl { int k; int m; mut int& r; public: constexpr Rl(mut int& x) : k(1), m(2), r(x) {} constexpr int get() mut { r = r + k; return r + m; } };"],
                "mut int a = 5; mut Rl h = Rl(a); int v = h.get(); return v + a;"),
    "rf_ro_last": (["export class Rr { int k; int m; int& r; public: constexpr Rr(int& x) : k(1), m(2), r(x) {} constexpr int get() { return r + k + m; } };"],
                   "int a = 5; Rr h = Rr(a); return h.get() + a;"),
    "rf_two": (["export class R2 { mut int& a; int k; mut int& b; public: constexpr R2(mut int& x, mut int& y) : a(x), k(3), b(y) {} constexpr int get() mut { a = a + k; b = b + 1; return a + b; } };"],
               "mut int x = 5; mut int y = 6; mut R2 h = R2(x, y); int v = h.get(); return v + x + y;"),
    "rf_three": (["export class R3 { int z; mut int& a; int k; mut int& b; int& c; public: constexpr R3(mut int& x, mut int& y, int& w) : z(2), a(x), k(7), b(y), c(w) {} constexpr int get() mut { a = a + 1; b = b + k; return a + b + c + z; } };"],
                 "mut int x = 8; mut int y = 9; int w = 10; mut R3 h = R3(x, y, w); int v = h.get(); return v + x + y;"),
    "rf_cleanup_before": ([_RS, "export class Rcb { std::string s; mut int& r; int k; public: constexpr Rcb(mut int& x) : s(std::string(\"ab\")), r(x), k(1) {} constexpr int get() mut { r = r + k; return r + int(s.size()); } };"],
                          "mut int a = 5; mut Rcb h = Rcb(a); int v = h.get(); return v + a;"),
    "rf_cleanup_after": ([_RS, "export class Rca { int k; int& r; std::string s; public: constexpr Rca(int& x) : k(1), r(x), s(std::string(\"ab\")) {} constexpr int get() { return r + k + int(s.size()); } };"],
                         "int a = 5; Rca h = Rca(a); return h.get() + a;"),
    "rf_nested": (["export class Rl { int k; int m; mut int& r; public: constexpr Rl(mut int& x) : k(1), m(2), r(x) {} constexpr int get() mut { r = r + k; return r + m; } };",
                   "export class Ro { int z; mut Rl h; public: constexpr Ro(Rl hh) : z(4), h(std::move(hh)) {} constexpr int get() mut { return z + h.get(); } };"],
                  "mut int a = 5; mut Ro o = Ro(Rl(a)); int v = o.get(); return v + a;"),
    "rf_nested_mid": (["export class Rm { int k; mut int& r; int m; public: constexpr Rm(mut int& x) : k(1), r(x), m(2) {} constexpr int get() mut { r = r + k; return r + m; } };",
                       "export class Rn { int z; mut Rm h; int w; public: constexpr Rn(Rm hh) : z(4), h(std::move(hh)), w(6) {} constexpr int get() mut { return z + w + h.get(); } };"],
                      "mut int a = 5; mut Rn o = Rn(Rm(a)); int v = o.get(); return v + a;"),
    "rf_late_last": (["export class Rt { int k; mut int& r; public: constexpr Rt(mut int& x, int n) : k(n * 2 + 1), r(x) { r = r + k; } constexpr int get() { return r; } };"],
                     "mut int a = 5; Rt h = Rt(a, 3); int v = h.get(); return v + a;"),
    "rf_late_first": (["export class Rs { mut int& r; int k; int m; public: constexpr Rs(mut int& x, int n) : r(x), k(n * 2 + 1), m(n) { r = r + k * m; } constexpr int get() { return r + m; } };"],
                      "mut int a = 5; Rs h = Rs(a, 3); int v = h.get(); return v + a;"),
}
PROGRAMS.update(REF)

# A terminator (switch, branch, loop test, select) whose operand is a place
# reached through a raw pointer, for agent A's stale-stage probe: payload
# switch, bool element by pointer arithmetic, bool field as a loop test,
# a field through a pointer to a pointer, a payload field, select, and a
# short-circuit pair.
TERM = {
    "tm_payload_ptr": (["export enum Tp { none, some(int v) };",
                        "constexpr int tp(const Tp* p) { unsafe { switch (*p) { case Tp::some(v): return v; case Tp::none: return 0; } } }"],
                       "Tp e = Tp::some(42); return tp(&e);"),
    "tm_bool_elem_ptr": (["constexpr int tb(const bool* p) { unsafe { if (*(p + 1)) { return 42; } return 0; } }"],
                         "bool[3] f = {false, true, false}; return tb(&f[0]);"),
    "tm_while_field_ptr": (["export class Tw { public: mut bool go = true; mut int n = 0; constexpr Tw() {} };",
                            "constexpr int tw(mut Tw* p) { unsafe { while (p->go) { p->n = p->n + 1; if (p->n == 42) { p->go = false; } } return p->n; } }"],
                           "mut Tw w = Tw(); return tw(&w);"),
    "tm_switch_ptrptr": (["export enum class Tc { a, b };",
                          "export class Ts { public: Tc c; constexpr Ts(Tc x) : c(x) {} };",
                          "constexpr int ts(const Ts* const* pp) { unsafe { switch ((*pp)->c) { case Tc::a: return 1; case Tc::b: return 42; } } return 0; }"],
                         "Ts s = Ts(Tc::b); const Ts* p = &s; return ts(&p);"),
    "tm_payload_field_ptr": (["export enum Tq { none, some(int v) };",
                              "export class Tf { public: int k; Tq e; constexpr Tf(int a, Tq b) : k(a), e(b) {} };",
                              "constexpr int tf(const Tf* p) { unsafe { switch (p->e) { case Tq::some(v): return v + p->k; case Tq::none: return p->k; } } }"],
                             "Tf f = Tf(2, Tq::some(40)); return tf(&f);"),
    "tm_select_ptr": (["constexpr int tsel(const bool* b) { unsafe { return *b ? 42 : 0; } }"],
                      "bool t = true; return tsel(&t);"),
    "tm_and_ptr": (["constexpr int tand(const bool* a, const int* b) { unsafe { if (*a && *b == 42) { return *b; } return 0; } }"],
                   "bool t = true; int v = 42; return tand(&t, &v);"),
}
PROGRAMS.update(TERM)

# Agent F's p58 (moved-from optional reassigned): the interpreter is wrong
# (coordinator ruling: the moved-from assignment bug); blocked on D's
# interpreter fix, so it is a ruled program (rulings.json "charges").
_OPT = ["import std.optional;", _RS,
        "export class So { public: mut std::string s{}; mut int b = 5; constexpr So() {} };"]
MOVED = {
    "opt_rv_reassign": (_OPT, "mut std::optional<So> x = std::optional<So>(So()); So y = std::move(x).value(); x = std::optional<So>(So()); return y.b + x.value().b;"),
    "opt_rv_reassign_empty": (_OPT, "mut std::optional<So> x = std::optional<So>(So()); So y = std::move(x).value(); x = std::optional<So>(); return y.b;"),
    "opt_rv_loop": (_OPT, "mut int t = 0; mut int i = 0; while (i < 3) { mut std::optional<So> x = std::optional<So>(So()); So y = std::move(x).value(); t = t + y.b; i = i + 1; } return t;"),
    "opt_rv_twice": (_OPT, "mut std::optional<So> x = std::optional<So>(So()); So y = std::move(x).value(); x = std::optional<So>(So()); So z = std::move(x).value(); x = std::optional<So>(So()); return y.b + z.b + x.value().b;"),
}
PROGRAMS.update(MOVED)

# Pointer-depth axis (verifier V13 finding 1, coordinator): a pointer to the
# whole local (path 0, control), to a field (1), a nested field (2), an
# array element (2) and an element of a nested array (4), crossed with a
# plain read, a whole reference, a mutable and a read-only part reference,
# and a part as a call argument. Every program is swept at every budget, so
# a part borrow that skips the pointer's own path charge differs at the
# budgets inside that path.
_PD_DECLS = [
    "export class Pds { public: mut int a = 1; mut int b = 2; constexpr Pds() {} };",
    "export class Pdm { public: mut Pds s{}; mut Pds[2] e = {Pds(), Pds()}; constexpr Pdm() {} };",
    "export class Pdt { public: mut Pdm m{}; mut Pdm[2] n = {Pdm(), Pdm()}; constexpr Pdt() {} };",
    "export constexpr int pd_get(int& r) { return r; }",
]
_PD_PLACES = {  # name: (root declaration, pointer initializer)
    "whole": ("mut Pds s{};", "&s"),
    "field": ("mut Pdm m{};", "&m.s"),
    "nfield": ("mut Pdt t{};", "&t.m.s"),
    "elem": ("mut Pdm m{};", "&m.e[1]"),
    "nelem": ("mut Pdt t{};", "&t.n[1].e[1]"),
}
_PD_ACCESS = {
    "read": "return p->b;",
    "wholeref": "mut Pds& r = *p; return r.b;",
    "partref": "mut int& r = p->b; return r;",
    "partro": "int& r = p->b; return r;",
    "partcall": "return pd_get(p->b);",
}
PD = {f"pd_{pl}_{ac}": (_PD_DECLS, f"{root} unsafe {{ mut Pds* p = {init}; {body} }}")
      for pl, (root, init) in _PD_PLACES.items() for ac, body in _PD_ACCESS.items()}
PROGRAMS.update(PD)
# Writes and calls through the pointer (agent G, E's item 3; coordinator
# V21): the five places above plus a heap object (a unique_ptr's referent)
# and a vector item, crossed with a member assign, a compound assign, an
# element assign through the pointee with the index from a call, and a
# mutating method call; a string_view operation through a pointer; and the
# member assign where the pointee is dead, moved from, destroyed (owner
# reset) or reallocated (vector push_back). Every budget.
_PW_DECLS = [
    "export class Pws { public: mut int a = 1; mut int z = 2; mut int[3] v = {4, 5, 6}; constexpr Pws() {} "
    "constexpr void set(int k) mut { this.z = k; } };",
    "export class Pwm { public: mut Pws s{}; mut Pws[2] e = {Pws(), Pws()}; constexpr Pwm() {} };",
    "export class Pwt { public: mut Pwm m{}; mut Pwm[2] n = {Pwm(), Pwm()}; constexpr Pwt() {} };",
    "export constexpr int pw_k() { return 2; }",
]
_PW_PLACES = {  # name: (root declarations, pointer initializer)
    "whole": ("mut Pws s{};", "&s"),
    "field": ("mut Pwm m{};", "&m.s"),
    "nfield": ("mut Pwt t{};", "&t.m.s"),
    "elem": ("mut Pwm m{};", "&m.e[1]"),
    "nelem": ("mut Pwt t{};", "&t.n[1].e[1]"),
    "heap": ("mut std::unique_ptr<Pws> u = std::make_unique<Pws>();", "&*u"),
    "item": ("mut std::vector<Pws> w{}; w.push_back(Pws()); w.push_back(Pws());", "&w[1]"),
}
_PW_ACCESS = {
    "assign": "p->z = 9; return p->z + p->a;",
    "compound": "p->z += 3; return p->z;",
    "elemassign": "(*p).v[pw_k()] = 9; return (*p).v[2] + (*p).v[0];",
    "method": "p->set(8); return p->z;",
}
PW = {f"pw_{pl}_{ac}": (_PW_DECLS, f"{root} unsafe {{ mut Pws* p = {init}; {body} }}")
      for pl, (root, init) in _PW_PLACES.items() for ac, body in _PW_ACCESS.items()}
PW["pw_sv"] = (_PW_DECLS, 'std::string_view sv = "abcd"; unsafe { const std::string_view* p = &sv; '
               "std::string_view c = *p; return int((*p).size()) + int(c.substr(1).size()); }")
# Not here: `(*p).substr(1)` through the pointer is refused while staging,
# on main 9a3b83089 as on 815b1af66 ("could not be staged as verified MIR");
# reported to G and the coordinator (phase4/b/pw/sv-variants).
# The member assign through a pointer whose pointee is no longer usable.
PW["pw_dead_assign"] = (_PW_DECLS, "mut Pws* p = nullptr; { mut Pws s{}; p = &s; } "
                        "unsafe { p->z = 9; return p->z; }")
PW["pw_moved_assign"] = (_PW_DECLS, "mut std::unique_ptr<Pws> u = std::make_unique<Pws>(); "
                         "mut Pws* p = &*u; std::unique_ptr<Pws> o = std::move(u); "
                         "unsafe { p->z = 9; return p->z + o->a; }")
# The pointee itself moved from (its owner is still alive).
PW["pw_movedval_assign"] = (_PW_DECLS, "mut Pws s{}; mut Pws* p = &s; Pws o = std::move(s); "
                            "unsafe { p->z = 9; return p->z + o.z; }")
PW["pw_reset_assign"] = (_PW_DECLS, "mut std::unique_ptr<Pws> u = std::make_unique<Pws>(); "
                         "mut Pws* p = &*u; u.reset(); unsafe { p->z = 9; return p->z; }")
PW["pw_realloc_assign"] = (_PW_DECLS, "mut std::vector<Pws> w{}; w.push_back(Pws()); mut Pws* p = &w[0]; "
                           "for (mut int i = 0; i < 8; i++) { w.push_back(Pws()); } "
                           "unsafe { p->z = 9; return p->z; }")
PROGRAMS.update(PW)
# A reference into a payload variant while the variant is changed through a
# pointer (verifier RESULT V26 finding 1, coordinator): the interpreter fails
# 5 at the next use of the reference; a build that does not check the
# variant reads or writes the new variant's bytes. Read, read through a
# switch on the pointer, write, passed to a function, a variant in a heap
# object, the outer enum of a nested pair, and a reference formed from a
# pointer into the variant (read and write). The verifier's programs
# (review/verifier/v26_enum.py, v26_more.py), unchanged. Every budget.
_PV_DECLS = [
    "export class S { public: mut int a = 1; mut int b = 2; mut int[3] v = {4, 5, 6}; constexpr S() {} "
    "constexpr S(int k) : a(k), b(k + 1) {} };",
    "export enum class I { none, num(int n), sub(S s), two(int x, int y) };",
    "export enum class O { none, in(I i, int t), arr(I[2] k, int t), box(S s) };",
    "export class H { public: mut int k = 3; mut I e = I::num(7); mut I[2] w = {I::num(8), I::sub(S(9))}; "
    "mut O o = O::in(I::num(5), 6); constexpr H() {} };",
    "export constexpr int* at(mut int& z) { unsafe { return &z; } }",
    "export constexpr int use(S& s) { return s.a + s.v[2]; }",
]
_PV_G = ("mut I e = I::sub(S(3)); mut int* p = nullptr; switch (e) { case I::sub(mut auto& s): "
         "{ p = at(s.v[1]); break; } default: { break; } } ")
PV = {
    "pv_b_chg": "mut I e = I::sub(S(3)); mut I* q = &e; switch (e) { case I::sub(auto& s): "
                "{ unsafe { *q = I::num(1); } return s.v[1]; } default: return 0; }",
    "pv_b_num": "mut I e = I::two(3, 4); mut I* q = &e; switch (e) { case I::two(auto& x, auto& y): "
                "{ unsafe { *q = I::num(9); } return x; } default: return 0; }",
    "pv_b_pchg": "mut I e = I::two(3, 4); mut I* q = &e; unsafe { switch (*q) { case I::two(auto& x, auto& y): "
                 "{ *q = I::num(9); return x; } default: return 0; } }",
    "pv_b_chgw": "mut I e = I::two(3, 4); mut I* q = &e; switch (e) { case I::two(x, mut auto& y): "
                 "{ unsafe { *q = I::num(1); } y = 5; return x; } default: return 0; }",
    "pv_g_call": "mut I e = I::sub(S(3)); mut I* q = &e; unsafe { switch (*q) { case I::sub(auto& s): "
                 "{ *q = I::num(9); return use(s); } default: return 0; } }",
    "pv_g_heap": "mut std::unique_ptr<H> h = std::make_unique<H>(); mut H* q = &*h; unsafe { switch (h->e) { "
                 "case I::num(auto& n): { q->e = I::none; return n; } default: return 0; } }",
    "pv_g_out": "mut O e = O::in(I::sub(S(3)), 6); mut O* q = &e; unsafe { switch (*q) { case O::in(auto& i, auto& t): "
                "{ switch (i) { case I::sub(auto& s): { *q = O::none; return s.v[1]; } default: return 1; } } "
                "default: return 0; } }",
    "pv_v_ref": _PV_G + "unsafe { mut int& r = *p; e = I::num(1); return r; }",
    "pv_v_refw": _PV_G + "unsafe { mut int& r = *p; e = I::num(1); r = 4; return 1; }",
}
# Coverage forms the verifier requires before Phase 4 (RESULT V26, coordinator
# TASK V28): a switch through an index (p[1], p->w[1], p->w[k] and p->w[k]
# past the end), re-forming a pointer (q = &*p) below a variant, and a
# switch on a member through a null pointer. Native refuses them today, so
# the gate blocks until they work. The verifier's programs, unchanged.
_PV_DECLS.append("export constexpr int rh(const H* p) { unsafe { switch (p->e) { case I::num(auto& n): "
                 "return n + p->k; default: return p->k; } } }")
_PV_F = "mut H h{}; mut I* p = nullptr; unsafe { "
PV.update({
    "pv_f_el1": _PV_F + "p = &h.w[0]; switch (p[1]) { case I::sub(auto& s): return s.a; default: return 0; } }",
    "pv_f_mem1": _PV_F + "mut H* q = &h; switch (q->w[1]) { case I::sub(auto& s): return s.a; default: return 0; } }",
    "pv_f_memk": _PV_F + "mut H* q = &h; mut int k = 1; switch (q->w[k]) { case I::sub(auto& s): return s.a; "
                 "default: return 0; } }",
    "pv_f_memx": _PV_F + "mut H* q = &h; mut int k = 2; switch (q->w[k]) { case I::sub(auto& s): return s.a; "
                 "default: return 0; } }",
    "pv_v_reform": _PV_G + "mut int* q = nullptr; unsafe { q = &*p; } e = I::num(1); unsafe { return *q; }",
    "pv_t_hnull": "H* p = nullptr; return rh(p);",
})
PROGRAMS.update({n: (_PV_DECLS, b) for n, b in PV.items()})
# Forms native still refuses (verifier RESULTS V25, V27, V28; coordinator):
# replacing a member that needs cleanup through a pointer (a destructor, a
# string), writes through an index (p[1].a = 7, p[j].v[j] += j, past the
# end), a negative index below a pointer to a member (reads, writes, a
# compound write and an element address: native charged 1-2 more steps),
# operators on the pointee ((*p)[1], (*p)[1] += 6, *p + 4, *p += 4, and
# (*p)[i] on a std::vector) and a method called through an index
# (p[2].bump(5)). The verifier's programs (review/verifier/v25_flow_defs.py,
# v25_neg.py, v27_calls.py), unchanged; declarations exported as its
# harness does. The gate blocks until they work. Every budget.
_PC_V25 = ['export class I { public: mut int z = 7; constexpr I() {} constexpr I(int k) : z(k) {} };\nexport class S { public: mut int a = 1; mut int b = 2; mut int[3] v = {4, 5, 6}; mut I i{}; mut I[2] w = {I(1), I(2)}; constexpr S() {} constexpr S(int k) : a(k), b(k + 1) {} };\nexport class M { public: mut S s{}; mut S[2] e = {S(3), S(5)}; constexpr M() {} };\nexport class D { public: mut int a = 1; mut int b = 2; constexpr D(int k) : a(k) {} ~D() { this.a = 0; } };\nexport class H { public: mut D d = D(3); mut std::string t = std::string("ab"); mut int n = 5; constexpr H() {} };\nexport class U { public: mut std::unique_ptr<int> p = std::make_unique<int>(4); mut int n = 1; constexpr U() {} };\nexport class Q { public: mut U u{}; mut S s{}; constexpr Q() {} };\nexport enum E { none, one(int x), two(S x, int y) };\nexport class G { public: mut E e = E::one(3); mut int n = 1; constexpr G() {} };\nexport constexpr int sum(S& s) { return s.a * 1000 + s.b * 100 + s.v[0] + s.v[1] + s.v[2] + s.i.z + s.w[0].z + s.w[1].z; }\nexport constexpr int eat(U u) { return u.n; }\nexport constexpr int big(int k) { return k; }']
_PC_V27 = ['export class N { public: mut int v = 1; mut int[3] a = {1, 2, 3}; constexpr N() {} constexpr N(int k) : v(k) {}\n  constexpr void bump(int k) mut { this.v += k; this.a[1] += k; } constexpr int peek() { return this.v + this.a[1]; } constexpr int take() && { return this.v; }\n  constexpr mut int& slot(int i) mut { return this.a[i]; } constexpr mut N& self() mut { return this; } constexpr mut int& operator[](int i) mut { return this.a[i]; }\n  constexpr void operator+=(int k) mut { this.v = this.v + k; } constexpr int operator+(int k) { return this.v + k; } static constexpr int make() { return 3; } };\nexport class T { public: mut std::string_view s = "abc"; mut std::string t = std::string("wxyz"); mut N n{}; mut N[2] e = {N(5), N(6)}; constexpr T() {} constexpr int all() { return int(this.s.size()) + this.n.peek(); } constexpr void deep(int k) mut { this.n.bump(k); this.e[1].bump(k); } };\nexport class D { public: mut int v = 2; constexpr D() {} ~D() { this.v = 0; } constexpr void bump() mut { this.v++; } constexpr int get() { return this.v; } };\nexport constexpr int ln(const std::string_view* p) { unsafe { return int((*p).size()) * 10 + ((*p).empty() ? 1 : 0); } }\nexport constexpr void kick(mut N* p, int k) { unsafe { p->bump(k); } }']
PC = {
    "pc_cl_d": (_PC_V25, 'mut H t{}; unsafe { mut H* p = &t; p->d = D(8); return t.d.a; }'),
    "pc_cl_str": (_PC_V25, 'mut H t{}; unsafe { mut H* p = &t; p->t = std::string("xyz"); return int(t.t.size()); }'),
    "pc_ix_w": (_PC_V25, 'mut S[3] t = {S(1), S(2), S(3)}; unsafe { mut S* p = &t[0]; p[1].a = 7; return t[1].a; }'),
    "pc_ix_c": (_PC_V25, 'mut S[3] t = {S(1), S(2), S(3)}; unsafe { mut S* p = &t[0]; mut int j = 2; p[j].v[j] += j; return t[2].v[2]; }'),
    "pc_ix_past": (_PC_V25, 'mut S[3] t = {S(1), S(2), S(3)}; unsafe { mut S* p = &t[0]; mut int j = 3; p[j].a = 7; return 1; }'),
    "pc_fld_rd_el": (_PC_V25, 'mut M t{}; unsafe { mut S* p = &t.s; mut int k = -1; return p->v[k]; } return 1;'),
    "pc_fld_rd_obj": (_PC_V25, 'mut M t{}; unsafe { mut S* p = &t.s; mut int k = -1; return p->w[k].z; } return 1;'),
    "pc_fld_wr_el": (_PC_V25, 'mut M t{}; unsafe { mut S* p = &t.s; mut int k = -1; p->v[k] = 9; } return 1;'),
    "pc_fld_wr_obj": (_PC_V25, 'mut M t{}; unsafe { mut S* p = &t.s; mut int k = -1; p->w[k].z = 9; } return 1;'),
    "pc_fld_wr_c": (_PC_V25, 'mut M t{}; unsafe { mut S* p = &t.s; mut int k = -1; p->v[k] += 9; } return 1;'),
    "pc_fld_addr": (_PC_V25, 'mut M t{}; unsafe { mut S* p = &t.s; mut int k = -1; mut int* q = &p->v[k]; } return 1;'),
    "pc_loc_ix": (_PC_V27, 'mut N o{}; mut N* p = &o; unsafe { (*p)[1] = 6; return p->peek(); }'),
    "pc_loc_ixc": (_PC_V27, 'mut N o{}; mut N* p = &o; unsafe { (*p)[1] += 6; return p->peek(); }'),
    "pc_loc_plus": (_PC_V27, 'mut N o{}; mut N* p = &o; unsafe { p->v = *p + 4; return p->peek(); }'),
    "pc_loc_pluseq": (_PC_V27, 'mut N o{}; mut N* p = &o; unsafe { *p += 4; return p->peek(); }'),
    "pc_v_vec": (_PC_V27, 'mut std::vector<int> o{}; mut std::vector<int>* p = &o; unsafe { p->push_back(4); p->push_back(5); return int(p->size()) * 10 + (*p)[1u64]; }'),
    "pc_a_index": (_PC_V27, 'mut N[3] o = {N(1), N(2), N(3)}; mut N* p = &o[0]; unsafe { p[2].bump(5); } return o[2].v;'),
}
PROGRAMS.update(PC)
# References into a variant reached three other ways (verifier RESULT V29,
# coordinator): `this` in a method of an object inside the variant (read a
# member, an element by index, write, call a method, call a getter), a
# reference held in a class field (int& and S& fields, read, element, copy of
# the holder, and writes through a mut int& field), a switch on a reference
# to an inner enum after the outer changed, and a mutable part reference
# formed after the change. The interpreter fails 5; native must too. The
# verifier's programs (review/verifier/v29_ref.py), unchanged; declarations
# exported as its harness does. Every budget, no ruling.
_VR_V29 = ['export class S { public: mut int a = 1; mut int b = 2; mut int[3] v = {4, 5, 6}; constexpr S() {} constexpr S(int k) : a(k), b(k + 1) {}\n  constexpr int sum() { return this.a + this.v[1]; } constexpr void add(int k) mut { this.a = this.a + k; } constexpr mut int& el(int i) mut { return this.v[i]; } };\nexport enum class I { none, num(int n), sub(S s), two(int x, int y) };\nexport enum class O { none, in(I i, int t), arr(I[2] k, int t), box(S s) };\nexport class M { public: mut S s{}; mut I e = I::none; constexpr M() {} constexpr M(int k) : s(S(k)) {}\n  constexpr int chg(mut X* q) { unsafe { *q = X::num(1); } return this.s.a; } constexpr int chgk(mut X* q, int k) { unsafe { *q = X::num(1); } return this.s.v[k]; }\n  constexpr int chgw(mut X* q) mut { unsafe { *q = X::num(1); } this.s.a = 4; return 1; } constexpr int chgm(mut X* q) { unsafe { *q = X::num(1); } return this.s.sum(); } constexpr int own(mut X* q) { unsafe { *q = X::num(1); } return this.get(); } constexpr int get() { return this.s.b; } };\nexport enum class X { none, num(int n), m(M v), txt(std::string t) };\nexport class F { public: int& r; mut int k = 0; constexpr F(int& z) : r(z) {} constexpr int get() { return this.r; } };\nexport class W { public: mut int& r; constexpr W(mut int& z) : r(z) {} constexpr void set(int k) mut { this.r = k; } };\nexport class FS { public: S& r; constexpr FS(S& z) : r(z) {} constexpr int get() { return this.r.a + this.r.v[2]; } };\nexport class Ed { public: mut I& r; constexpr Ed(mut I& z) : r(z) {} constexpr void clear() mut { this.r = I::num(1); } };\nexport constexpr int byv(S s) { return s.a; }\nexport constexpr int byr(int& z) { return z; }\nexport constexpr int byr2(S& s, int k) { return s.v[k]; }\nexport constexpr int late(S& s, mut I* q) { unsafe { *q = I::num(1); } return s.b; }\nexport constexpr int latek(int[3]& v, mut I* q, int k) { unsafe { *q = I::num(1); } return v[k]; }\nexport constexpr int& pass(int& z) { return z; }\nexport constexpr int* at(mut int& z) { unsafe { return &z; } }\nexport constexpr int pk2(int& x, int& y) { return x + y; }\nexport constexpr int pk<Args...>(Args&... z) { return pk2(z...); }']
VR = {
    "vr_t_chg": (_VR_V29, 'mut X e = X::m(M(3)); mut X* q = &e; switch (e) { case X::m(mut auto& v): { return v.chg(q); } default: return 0; }'),
    "vr_t_chgk": (_VR_V29, 'mut X e = X::m(M(3)); mut X* q = &e; switch (e) { case X::m(mut auto& v): { return v.chgk(q, 1); } default: return 0; }'),
    "vr_t_chgw": (_VR_V29, 'mut X e = X::m(M(3)); mut X* q = &e; switch (e) { case X::m(mut auto& v): { return v.chgw(q); } default: return 0; }'),
    "vr_t_chgm": (_VR_V29, 'mut X e = X::m(M(3)); mut X* q = &e; switch (e) { case X::m(mut auto& v): { return v.chgm(q); } default: return 0; }'),
    "vr_t_own": (_VR_V29, 'mut X e = X::m(M(3)); mut X* q = &e; switch (e) { case X::m(mut auto& v): { return v.own(q); } default: return 0; }'),
    "vr_p_fld": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { F f{s.a}; unsafe { *q = I::num(9); } return f.get(); } default: return 0; }'),
    "vr_p_fldr": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { F f{s.a}; unsafe { *q = I::num(9); } return f.r; } default: return 0; }'),
    "vr_p_flds": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { FS f{s}; unsafe { *q = I::num(9); } return f.get(); } default: return 0; }'),
    "vr_p_fldsr": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { FS f{s}; unsafe { *q = I::num(9); } return f.r.b; } default: return 0; }'),
    "vr_p_fldsk": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { FS f{s}; unsafe { *q = I::num(9); } return f.r.v[k]; } default: return 0; }'),
    "vr_p_fldcopy": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { F f{s.a}; F g = f; unsafe { *q = I::num(9); } return g.r; } default: return 0; }'),
    "vr_p_wfld": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(mut auto& s): { mut W f{s.a}; unsafe { *q = I::num(9); } f.set(4); return 1; } default: return 0; }'),
    "vr_p_wfldr": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(mut auto& s): { mut W f{s.a}; unsafe { *q = I::num(9); } f.r = 4; return 1; } default: return 0; }'),
    "vr_n_sw": (_VR_V29, 'mut O e = O::in(I::sub(S(3)), 6); mut O* q = &e; switch (e) { case O::in(auto& i, auto& t): { unsafe { *q = O::none; } switch (i) { case I::sub(auto& s): return s.a; default: return 1; } } default: return 0; }'),
    "vr_u_wbind": (_VR_V29, 'mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(mut auto& s): { unsafe { *q = I::num(9); } mut int& z = s.b; z = 4; return 1; } default: return 0; }'),
}
PROGRAMS.update(VR)
# A class that stores a MUTABLE reference field from a constructor
# parameter (verifier RESULT V31, new fault): native charges the entry
# loan's field before the initializers run, so a failing earlier
# initializer gives a different step count, and limits stop elsewhere or
# get "invalid procedural host response". No enum and no raw pointer. All
# 26 of the verifier's programs (review/verifier/v31_lim.py), unchanged,
# declarations exported as its harness does. Every budget, no ruling.
_MR_P0 = ['export class W { public: mut int& r; constexpr W(mut int& z) : r(z) {} constexpr void set(int k) mut { this.r = k; } constexpr int get() { return this.r; } };\nexport class W2 { public: mut int& r; mut int t = 0; constexpr W2(mut int& z, int k) : r(z), t(k) {} };\nexport class F { public: int& r; constexpr F(int& z) : r(z) {} };\nexport class S { public: mut int a = 1; mut int[3] v = {4, 5, 6}; constexpr S() {} };\nexport enum class I { none, num(int n), sub(S s) };\nexport constexpr int by(mut W w) { w.r = 4; return 1; }']
_MR_P1 = ['export class W { public: mut int& r; constexpr W(mut int& z) : r(z) {} constexpr void set(int k) mut { this.r = k; } constexpr int get() { return this.r; } };\nexport class W2 { public: mut int& r; mut int t = 0; constexpr W2(mut int& z, int k) : r(z), t(k) {} };\nexport class F { public: int& r; constexpr F(int& z) : r(z) {} };\nexport class S { public: mut int a = 1; mut int[3] v = {4, 5, 6}; constexpr S() {} };\nexport enum class I { none, num(int n), sub(S s) };\nexport constexpr int by(mut W w) { w.r = 4; return 1; }\nexport class WS { public: mut S& r; constexpr WS(mut S& z) : r(z) {} };\nexport class W3 { public: mut int& p; mut int& q; constexpr W3(mut int& x, mut int& y) : p(x), q(y) {} };\nexport class WF { public: int& p; mut int& q; constexpr WF(int& x, mut int& y) : p(x), q(y) {} };\nexport class WT { public: mut int t = 2; mut int& q; constexpr WT(mut int& y) : t(y + 1), q(y) {} };\nexport class O { public: mut W w; mut int t = 1; constexpr O(mut int& y) : w(W(y)) {} };']
_MR_P2 = ['export class W { public: mut int& r; constexpr W(mut int& z) : r(z) {} constexpr void set(int k) mut { this.r = k; } constexpr int get() { return this.r; } };\nexport class W2 { public: mut int& r; mut int t = 0; constexpr W2(mut int& z, int k) : r(z), t(k) {} };\nexport class F { public: int& r; constexpr F(int& z) : r(z) {} };\nexport class S { public: mut int a = 1; mut int[3] v = {4, 5, 6}; constexpr S() {} };\nexport enum class I { none, num(int n), sub(S s) };\nexport constexpr int by(mut W w) { w.r = 4; return 1; }\nexport class WS { public: mut S& r; constexpr WS(mut S& z) : r(z) {} };\nexport class W3 { public: mut int& p; mut int& q; constexpr W3(mut int& x, mut int& y) : p(x), q(y) {} };\nexport class WF { public: int& p; mut int& q; constexpr WF(int& x, mut int& y) : p(x), q(y) {} };\nexport class WT { public: mut int t = 2; mut int& q; constexpr WT(mut int& y) : t(y + 1), q(y) {} };\nexport class O { public: mut W w; mut int t = 1; constexpr O(mut int& y) : w(W(y)) {} };\nexport class Z1 { public: mut int t = 2; mut int& q; constexpr Z1(mut int& y, int d) : t(10 / d), q(y) {} };\nexport class Z2 { public: mut int& q; mut int t = 2; constexpr Z2(mut int& y, int d) : q(y), t(10 / d) {} };\nexport class Z3 { public: mut int t = 2; int& q; constexpr Z3(int& y, int d) : t(10 / d), q(y) {} };\nexport class Z4 { public: mut int t = 2; mut int& q; constexpr Z4(mut int& y, int d) : t(1), q(y) { this.t = 10 / d; } };']
MR = {
    "mr_loc": (_MR_P0, 'mut int a = 3; mut W f{a}; f.r = 4; return a;'),
    "mr_locr": (_MR_P0, 'mut int a = 3; F f{a}; return f.r;'),
    "mr_set": (_MR_P0, 'mut int a = 3; mut W f{a}; f.set(5); return a;'),
    "mr_fld": (_MR_P0, 'mut S s{}; mut W f{s.a}; f.r = 4; return s.a;'),
    "mr_el": (_MR_P0, 'mut S s{}; mut int k = 1; mut W f{s.v[k]}; f.r = 4; return s.v[1];'),
    "mr_two": (_MR_P0, 'mut int a = 3; mut W2 f{a, 4}; f.r = f.t; return a;'),
    "mr_copy": (_MR_P0, 'mut int a = 3; mut W f{a}; mut int b = f.get(); return b;'),
    "mr_tmp": (_MR_P0, 'mut int a = 3; return W(a).get();'),
    "mr_var": (_MR_P0, 'mut I e = I::sub(S()); switch (e) { case I::sub(mut auto& s): { mut W f{s.a}; f.r = 4; return s.a; } default: return 0; }'),
    "mr_varr": (_MR_P0, 'mut I e = I::sub(S()); switch (e) { case I::sub(mut auto& s): { F f{s.a}; return f.r; } default: return 0; }'),
    "mr_varm": (_MR_P0, 'mut I e = I::sub(S()); switch (e) { case I::sub(mut auto& s): { mut int& z = s.a; z = 4; return s.a; } default: return 0; }'),
    "mr_varp": (_MR_P0, 'mut I e = I::sub(S()); mut I* q = &e; switch (e) { case I::sub(mut auto& s): { mut W f{s.a}; f.r = 4; return s.a; } default: return 0; }'),
    "mr_varel": (_MR_P0, 'mut I e = I::sub(S()); mut int k = 1; switch (e) { case I::sub(mut auto& s): { mut W f{s.v[k]}; f.r = 4; return s.v[1]; } default: return 0; }'),
    "mr_varw": (_MR_P0, 'mut I e = I::sub(S()); switch (e) { case I::sub(mut auto& s): { mut W f{s.a}; return 1; } default: return 0; }'),
    "mr_num": (_MR_P0, 'mut I e = I::num(3); switch (e) { case I::num(mut auto& n): { mut W f{n}; f.r = 4; return n; } default: return 0; }'),
    "mr_s2": (_MR_P1, 'mut S s{}; mut WS f{s}; f.r.a = 4; return s.a;'),
    "mr_m2": (_MR_P1, 'mut int a = 3; mut int b = 5; mut W3 f{a, b}; f.p = f.q; return a;'),
    "mr_cm": (_MR_P1, 'mut int a = 3; mut int b = 5; mut WF f{a, b}; f.q = f.p; return b;'),
    "mr_tf": (_MR_P1, 'mut int a = 3; mut WT f{a}; f.q = f.t; return a;'),
    "mr_nest": (_MR_P1, 'mut int a = 3; mut O f{a}; f.w.r = 8; return a;'),
    "mr_z1": (_MR_P2, 'mut int a = 3; mut int d = 0; mut Z1 f{a, d}; return 1;'),
    "mr_z2": (_MR_P2, 'mut int a = 3; mut int d = 0; mut Z2 f{a, d}; return 1;'),
    "mr_z3": (_MR_P2, 'mut int a = 3; mut int d = 0; Z3 f{a, d}; return 1;'),
    "mr_z4": (_MR_P2, 'mut int a = 3; mut int d = 0; mut Z4 f{a, d}; return 1;'),
    "mr_z1ok": (_MR_P2, 'mut int a = 3; mut int d = 2; mut Z1 f{a, d}; f.q = f.t; return a;'),
    "mr_cmr": (_MR_P2, 'mut int a = 3; mut int b = 5; WF f{a, b}; return f.p + f.q;'),
}
PROGRAMS.update(MR)
# An element's address through a pointer with the index in range, then
# read and written through (verifier RESULT V31 item 1; pc_fld_addr is the
# negative index only). The verifier has no program for it: written by B
# in the shape of its v25_neg.py, over v25_neg's three referents (a local,
# a member, an array element of a member). Ordinary value 99.
_PC_ADDR = "mut int k = 1; mut int* q = &p->v[k]; *q += 4; return *q * 10 + p->v[1]; } return 1;"
PC_ADDR = {
    "pc_loc_addr_in": (_PC_V25, "mut S t{}; unsafe { mut S* p = &t; " + _PC_ADDR),
    "pc_fld_addr_in": (_PC_V25, "mut M t{}; unsafe { mut S* p = &t.s; " + _PC_ADDR),
    "pc_elt_addr_in": (_PC_V25, "mut M t{}; unsafe { mut S* p = &t.e[1]; *p = S(); " + _PC_ADDR),
}
PROGRAMS.update(PC_ADDR)
# The pc_* address and operator programs again, with the pointer at an
# array element (&g[1]) and at a member of an element (&g[1].m) instead of
# a local (coordinator, 2026-12-18: E's combination fault charged one step
# less per operand, which a pointer to a local cannot show, since its path
# costs nothing). Written by B; the declarations are the verifier's, with
# holder classes added for the member-of-element forms. Every budget, no
# ruling.
_PC_V25H = [_PC_V25[0] + "\nexport class SH { public: mut S m{}; mut int n = 1; constexpr SH() {} };"]
_PC_V27H = [_PC_V27[0] + "\nexport class NH { public: mut int n = 1; mut N m{}; constexpr NH() {} };"]
_PC_EL25 = "mut S[3] g = {S(1), S(2), S(3)}; unsafe { mut S* p = &g[1]; "
_PC_EM25 = "mut SH[3] g = {SH(), SH(), SH()}; unsafe { mut S* p = &g[1].m; "
_PC_EL27 = "mut N[3] g = {N(1), N(2), N(3)}; mut N* p = &g[1]; "
_PC_EM27 = "mut NH[3] g = {NH(), NH(), NH()}; mut N* p = &g[1].m; "
_PC_NEG = "mut int k = -1; mut int* q = &p->v[k]; } return 1;"
PC_PATH = {
    "pc_el_addr_in": (_PC_V25H, _PC_EL25 + _PC_ADDR),
    "pc_elm_addr_in": (_PC_V25H, _PC_EM25 + _PC_ADDR),
    "pc_el_addr_neg": (_PC_V25H, _PC_EL25 + _PC_NEG),
    "pc_elm_addr_neg": (_PC_V25H, _PC_EM25 + _PC_NEG),
    "pc_el_ix": (_PC_V27H, _PC_EL27 + "unsafe { (*p)[1] = 6; return p->peek(); }"),
    "pc_elm_ix": (_PC_V27H, _PC_EM27 + "unsafe { (*p)[1] = 6; return p->peek(); }"),
    "pc_el_ixc": (_PC_V27H, _PC_EL27 + "unsafe { (*p)[1] += 6; return p->peek(); }"),
    "pc_elm_ixc": (_PC_V27H, _PC_EM27 + "unsafe { (*p)[1] += 6; return p->peek(); }"),
    "pc_el_plus": (_PC_V27H, _PC_EL27 + "unsafe { p->v = *p + 4; return p->peek(); }"),
    "pc_elm_plus": (_PC_V27H, _PC_EM27 + "unsafe { p->v = *p + 4; return p->peek(); }"),
    "pc_el_pluseq": (_PC_V27H, _PC_EL27 + "unsafe { *p += 4; return p->peek(); }"),
    "pc_elm_pluseq": (_PC_V27H, _PC_EM27 + "unsafe { *p += 4; return p->peek(); }"),
    "pc_el_index": (_PC_V27H, _PC_EL27 + "unsafe { p[1].bump(5); } return g[2].v;"),
    "pc_elm_index": (_PC_V27H, "mut NH[3] g = {NH(), NH(), NH()}; mut N* p = &g[1].m; unsafe { p->bump(5); } "
                     "return g[1].m.v;"),
}
PROGRAMS.update(PC_PATH)
# Operators with two operands through pointers (each operand's path is
# charged): the verifier's v41_ops.py forms minus, eq, lt, mix and argsub
# and its declarations (exported as its harness does), with both pointers
# at elements of one array, at members of two elements, and at int
# elements and members for the built-in operators. Written by B (same
# coordinator task). Every budget, no ruling.
_PC_V41H = ['export class N { public: mut int v = 1; mut int[3] a = {1, 2, 3}; constexpr N() {} constexpr N(int k) : v(k) {}\n  constexpr void operator+=(int k) mut { this.v = this.v + k; } constexpr int operator+(int k) { return this.v + k; }\n  constexpr int operator-(N& o) { return this.v - o.v; } constexpr bool operator==(N& o) { return this.v == o.v; } constexpr bool operator<(N& o) { return this.v < o.v; }\n  constexpr mut int& operator[](int i) mut { return this.a[i]; } constexpr int operator()(int i) mut { this.v = this.v + i; return this.v; }\n  constexpr int operator-() { return 0 - this.v; } constexpr void operator++() mut { this.v = this.v + 1; }\n  constexpr void bump(int k) mut { this.v += k; } constexpr int peek() { return this.v + this.a[1]; } };\nexport class T { public: mut int h = 1; mut N n{}; mut N[2] e = {N(5), N(6)}; constexpr T() {} };\nexport class D { public: mut int v = 2; constexpr D() {} ~D() { this.v = 0; } constexpr void operator+=(int k) mut { this.v = this.v + k; } constexpr int operator+(int k) { return this.v + k; } };\nexport constexpr int via(mut N* p) { unsafe { *p += 3; return *p + 1; } }\nexport class NH { public: mut int n = 1; mut N m{}; constexpr NH() {} };\n'
            'export class IH { public: mut int n = 1; mut int m = 4; mut int[2] w = {6, 8}; constexpr IH() {} };']
_PC_OPS2 = {"minus": "return *p - *q;", "eq": "if (*p == *q) { return 1; } return 0;",
            "lt": "if (*p < *q) { return 1; } return 0;", "mix": "return (*p + 1) + (*q + 1);",
            "argsub": "return *p + (*q)[1];", "viafn": "return via(p) + (*q - *q);"}
_PC_INT2 = {"iplus": "return *p + *q;", "iminus": "return *p - *q;", "imul": "return *p * *q;",
            "ieq": "if (*p == *q) { return 1; } return 0;", "ilt": "if (*p < *q) { return 1; } return 0;",
            "ipe": "*p += *q; return *p;", "iassign": "*p = *q; return *p;"}
_PC_REF2 = {"el": "mut N[3] g = {N(4), N(5), N(6)}; mut N* p = &g[1]; mut N* q = &g[2];",
            "elm": "mut NH[3] g = {NH(), NH(), NH()}; mut N* p = &g[1].m; mut N* q = &g[2].m;"}
_PC_IREF2 = {"el": "mut int[3] g = {4, 5, 6}; mut int* p = &g[1]; mut int* q = &g[2];",
             "elm": "mut IH[3] g = {IH(), IH(), IH()}; mut int* p = &g[1].m; mut int* q = &g[2].w[1];"}
PC_PATH2 = {f"pc_{r}_{n}": (_PC_V41H, "unsafe { " + a + " " + b + " }")
            for r, a in _PC_REF2.items() for n, b in _PC_OPS2.items()}
PC_PATH2.update({f"pc_{r}_{n}": (_PC_V41H, "unsafe { " + a + " " + b + " }")
                 for r, a in _PC_IREF2.items() for n, b in _PC_INT2.items()})
PROGRAMS.update(PC_PATH2)
# Operands that are members of a pointer's referent, the pointer at an
# array element (p = &g[1]; p->n): each operand's member is resolved below
# the element, so a call that designates its receiver must charge the
# element's path once per operand. Same declarations; written by B. No
# compound assignment (p->n += 4): main cannot stage it yet (a MIR
# construction error, the verifier's v41 mloc_n_pe), so it is not native's
# to answer.
_PC_MEL = "mut T[3] g = {T(), T(), T()}; mut T* p = &g[1]; mut T* q = &g[2];"
PC_PATH3 = {"pc_mel_" + n: (_PC_V41H, "unsafe { " + _PC_MEL + " " + b + " }") for n, b in {
    "eq_same": "if (p->n == p->n) { return 1; } return 0;",
    "eq_two": "if (p->n == q->n) { return 1; } return 0;",
    "eq_one": "if (p->n == g[0].n) { return 1; } return 0;",
    "minus": "return p->n - q->n;",
    "part": "return p->n - p->e[1];",
    "lt": "if (p->e[0] < q->n) { return 1; } return 0;",
    "plus": "return p->n + 2;",
    "sub": "return p->n[1];",
    "subw": "p->n[2] = 4; return p->n[2];",
    "call": "return p->n(3);",
    "neg": "return -p->n;",
    "inc": "++p->n; return p->n.v;",
    "arg": "return p->e[1] - p->n + q->e[0].v;",
}.items()}
PROGRAMS.update(PC_PATH3)
# Pending, not yet in PROGRAMS (coordinator, 2026-12-18): main cannot
# stage a compound member operator through a pointer (p->n += 4); D's main
# PR 1145 fixes it. Move it into PROGRAMS once 1145 has merged and the
# combination under test includes it.
PENDING = {"pc_mel_pe": (_PC_V41H, "unsafe { " + _PC_MEL + " p->n += 4; return p->n.v; }")}
# The programs RESULT V32 asks B to add, unchanged, declarations exported
# as the verifier's harness does. Every budget, no ruling.
#  - review/verifier/v32_legal.py: an array of classes holding references
#    into a variant read through an index (a_farr, a_farrc, a_fsarr,
#    finding 1), the variant check before a raw element address (x_rawv,
#    finding 2), and t_wkr (main ICE; the interpreter completes it).
#  - review/verifier/v32_ctl.py: a pack of references (pk_*, pks_loc,
#    finding 3: native must refuse where the interpreter does) and a
#    mutable reference bound to an element with a variable index (wb_*;
#    wb_sub, wb_subc and wb_ref wait on the main ICE).
_VL_V32 = ['export class S { public: mut int a = 1; mut int b = 2; mut int[3] v = {4, 5, 6}; constexpr S() {} constexpr S(int k) : a(k), b(k + 1) {}\n  constexpr int sum() { return this.a + this.v[1]; } constexpr void add(int k) mut { this.a += k; } constexpr int& el(int i) { return this.v[i]; } constexpr mut int& elm(int i) mut { return this.v[i]; } constexpr int at(int k) { return this.v[k]; } constexpr S& me() { return this; } };\nexport class T { public: mut S s{}; mut S[2] w = {S(1), S(2)}; mut int t = 7; constexpr T() {} constexpr T(int k) : s(S(k)) {} constexpr int deep(int k) { return this.w[k].v[k] + this.s.sum(); } constexpr void dw(int k) mut { this.w[k].v[k] = 9; this.s.add(2); } };\nexport enum class I { none, num(int n), sub(S s), tt(T t), arr(int[3] q) };\nexport enum class N { none, in(I i, int t), two(I x, I y) };\nexport enum class Q { none, txt(std::string t), vec(std::vector<int> v), own(std::unique_ptr<S> p), opt(std::optional<int> o) };\nexport class F { public: int& r; constexpr F(int& z) : r(z) {} constexpr int get() { return this.r; } };\nexport class W { public: mut int& r; constexpr W(mut int& z) : r(z) {} constexpr void set(int k) mut { this.r = k; } };\nexport class FS { public: S& r; constexpr FS(S& z) : r(z) {} constexpr int get(int k) { return this.r.a + this.r.v[k]; } };\nexport class FF { public: FS f; constexpr FF(S& z) : f(FS(z)) {} };\nexport class Hn { public: mut I e = I::sub(S(3)); mut I[2] es = {I::sub(S(5)), I::num(6)}; constexpr Hn() {}\n  constexpr int rd(int k) { switch (this.es[k]) { case I::sub(auto& s): return s.v[k] + s.a; case I::num(auto& n): return n; default: return 0; } } constexpr void wr() mut { switch (this.e) { case I::sub(mut auto& s): { s.a = 8; s.add(1); break; } default: { break; } } } };\nexport constexpr int touch(mut int* p) { unsafe { *p = *p + 1; return *p; } }\nexport constexpr S& pass(S& z) { return z; }\nexport constexpr int& passi(int& z) { return z; }\nexport constexpr mut S& passm(mut S& z) { return z; }\nexport constexpr int pk2(int& x, int& y) { return x + y; }\nexport constexpr int pk<Args...>(Args&... z) { return pk2(z...); }\nexport constexpr int pks2(S& x, S& y) { return x.a + y.b; }\nexport constexpr int pks<Args...>(Args&... z) { return pks2(z...); }\nexport constexpr int late(S& s, mut I* q) { unsafe { *q = I::num(1); } return s.b; }\n']
_VK_V32 = ['export class S { public: mut int a = 1; mut int b = 2; mut int[3] v = {4, 5, 6}; constexpr S() {} constexpr S(int k) : a(k), b(k + 1) {} constexpr int sum() { return this.a + this.b; } };\nexport enum class I { none, num(int n), sub(S s) };\nexport class F { public: int& r; constexpr F(int& z) : r(z) {} };\nexport constexpr int pk2(int& x, int& y) { return x + y; }\nexport constexpr int pk<Args...>(Args&... z) { return pk2(z...); }\nexport constexpr int pkv<Args...>(Args... z) { return pkv2(z...); }\nexport constexpr int pkv2(int x, int y) { return x + y; }\nexport constexpr int pks2(S& x, S& y) { return x.a + y.b; }\nexport constexpr int pks<Args...>(Args&... z) { return pks2(z...); }\n']
VL = {
    "vl_a_farr": (_VL_V32, 'mut int raw = 0; unsafe { mut int* rp = &raw; *rp = 1; } mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { F[2] fs = {F(s.a), F(s.b)}; return fs[k].r; } default: return 0; }'),
    "vl_a_farrc": (_VL_V32, 'mut int raw = 0; unsafe { mut int* rp = &raw; *rp = 1; } mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { F[2] fs = {F(s.a), F(s.b)}; return fs[1].r; } default: return 0; }'),
    "vl_a_fsarr": (_VL_V32, 'mut int raw = 0; unsafe { mut int* rp = &raw; *rp = 1; } mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { FS[2] fs = {FS(s), FS(s)}; return fs[k].r.v[k]; } default: return 0; }'),
    "vl_x_rawv": (_VL_V32, 'mut int raw = 0; unsafe { mut int* rp = &raw; *rp = 1; } mut I e = I::sub(S(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::sub(auto& s): { unsafe { *q = I::num(9); } unsafe { const int* z = &s.v[0]; return z[k]; } } default: return 0; }'),
    "vl_t_wkr": (_VL_V32, 'mut int raw = 0; unsafe { mut int* rp = &raw; *rp = 1; } mut I e = I::tt(T(3)); mut I* q = &e; mut int k = 1; switch (e) { case I::tt(mut auto& t): { S& z = t.w[k]; return z.v[k] + z.sum(); } default: return 0; }'),
    "vk_pk_loc": (_VK_V32, 'mut int a = 3; mut int b = 4; return pk(a, b);'),
    "vk_pk_fld": (_VK_V32, 'S s{3}; return pk(s.a, s.b);'),
    "vk_pks_loc": (_VK_V32, 'S s{3}; return pks(s, s);'),
    "vk_pk_sub": (_VK_V32, 'mut I e = I::sub(S(3)); mut int k = 1; switch (e) { case I::sub(auto& s): return pk(s.a, s.b); default: return 0; }'),
    "vk_wb_loc": (_VK_V32, 'mut S s{3}; mut int k = 1; mut int& z = s.v[k]; z++; return s.v[1];'),
    "vk_wb_sub": (_VK_V32, 'mut I e = I::sub(S(3)); mut int k = 1; switch (e) { case I::sub(mut auto& s): { mut int& z = s.v[k]; z++; return s.v[1]; } default: return 0; }'),
    "vk_wb_subc": (_VK_V32, 'mut I e = I::sub(S(3)); mut int k = 1; switch (e) { case I::sub(mut auto& s): { int& z = s.v[k]; return z; } default: return 0; }'),
    "vk_wb_subc2": (_VK_V32, 'mut I e = I::sub(S(3)); mut int k = 1; switch (e) { case I::sub(auto& s): { int& z = s.v[k]; return z; } default: return 0; }'),
    "vk_wb_sub1": (_VK_V32, 'mut I e = I::sub(S(3)); mut int k = 1; switch (e) { case I::sub(mut auto& s): { mut int& z = s.v[1]; z++; return s.v[1]; } default: return 0; }'),
    "vk_wb_ref": (_VK_V32, 'mut S t{3}; mut S& s = t; mut int k = 1; mut int& z = s.v[k]; z++; return s.v[1];'),
}
PROGRAMS.update(VL)
# Packs of references (verifier RESULT V32 finding 3), A's fifteen shapes
# (review/a/v32_pk.py), unchanged, declarations exported as the verifier's
# harness does. The interpreter refuses at the pack function's entry
# (failure 2) in thirteen; pk_val and pk_cond complete. Native must match at
# every budget. No ruling.
_AP_V32 = ['export class S { public: mut int a = 1; mut int b = 2; mut int[3] v = {4, 5, 6}; constexpr S() {} constexpr S(int k) : a(k), b(k + 1) {} constexpr int sum() { return this.a + this.b; } };\nexport enum class I { none, num(int n), sub(S s) };\nexport constexpr int pk2(int& x, int& y) { return x + y; }\nexport constexpr int pk<Args...>(Args&... z) { return pk2(z...); }\nexport constexpr int pku<Args...>(Args&... z) { return 5; }\nexport constexpr int pk1<Args...>(int k, Args&... z) { return k + pk2(z...); }\nexport constexpr int pkm2(mut int& x, int& y) { x += 1; return x + y; }\nexport constexpr int pkm<Args...>(mut Args&... z) { return pkm2(z...); }\nexport constexpr int pkv2(int x, int y) { return x + y; }\nexport constexpr int pkv<Args...>(Args... z) { return pkv2(z...); }\nexport constexpr int deep(int n, int& a, int& b) { if (n == 0) return pk(a, b); return deep(n - 1, a, b); }\nexport constexpr int pke<Args...>(Args&... z) { return 3; }\nexport class C { public: int t; constexpr C<Args...>(Args&... z) : t(pk2(z...)) {} };\nexport class M { public: int t = 1; constexpr M() {} constexpr int add<Args...>(Args&... z) { return this.t + pk2(z...); } };\nexport constexpr int nest<Args...>(Args&... z) { return pk(z...); }\n']
AP = {
    "ap_pk_loc": (_AP_V32, 'mut int a = 3; mut int b = 4; return pk(a, b);'),
    "ap_pk_fld": (_AP_V32, 'S s{3}; return pk(s.a, s.b);'),
    "ap_pk_el": (_AP_V32, 'S s{3}; mut int k = 1; return pk(s.v[k], s.v[2]);'),
    "ap_pk_sub": (_AP_V32, 'mut I e = I::sub(S(3)); mut int k = 1; switch (e) { case I::sub(auto& s): return pk(s.a, s.b); default: return 0; }'),
    "ap_pk_unused": (_AP_V32, 'mut int a = 3; mut int b = 4; return pku(a, b);'),
    "ap_pk_lead": (_AP_V32, 'mut int a = 3; mut int b = 4; return pk1(1, a, b);'),
    "ap_pk_mut": (_AP_V32, 'mut int a = 3; mut int b = 4; return pkm(a, b);'),
    "ap_pk_val": (_AP_V32, 'mut int a = 3; return pkv(a, 4);'),
    "ap_pk_deep": (_AP_V32, 'mut int a = 3; mut int b = 4; return deep(5, a, b);'),
    "ap_pk_after": (_AP_V32, 'mut int a = 3; mut int b = 4; mut int r = a + b; r += pkv(a, b); return r + pk(a, b);'),
    "ap_pk_ctor": (_AP_V32, 'mut int a = 3; mut int b = 4; C c{a, b}; return c.t;'),
    "ap_pk_meth": (_AP_V32, 'mut int a = 3; mut int b = 4; M m{}; return m.add(a, b);'),
    "ap_pk_nest": (_AP_V32, 'mut int a = 3; mut int b = 4; return nest(a, b);'),
    "ap_pk_one": (_AP_V32, 'mut int a = 3; return pke(a);'),
    "ap_pk_cond": (_AP_V32, 'mut int a = 3; mut int b = 4; if (a > 5) { return pk(a, b); } return a + b;'),
}
PROGRAMS.update(AP)
# Pointers to dead objects (verifier RESULT V35, faults left, owner E):
# arithmetic on a pointer into a dead object (fault 1), a negative index
# below a dead referent (2), p[j] with j != 0 on a dead single object or
# member (3), and comparing a pointer whose allocation was released (4).
# The programs V35 names, from review/verifier/v35_idx.py (di_) and
# v35_dead.py (dd_), unchanged, declarations exported as the verifier's
# harness does; fault 2 as the full cross product V35 names and fld_* as
# every fld_ program. Most are undefined as ordinary programs (the
# verifier runs them through nort.py); the sweep compiles only. Every
# budget, no ruling: they block until E fixes them.
_DI_V35 = ['export class I { public: mut int z = 7; mut int[2] g = {8, 9}; constexpr I() {} };\nexport class S { public: mut int b = 2; mut int[3] v = {4, 5, 6}; mut I[2] w = {I(), I()}; mut int[2][3] m = {{1, 2, 3}, {4, 5, 6}}; constexpr S() {} };\nexport class K { public: mut int h = 1; mut S[2] e = {S(), S()}; constexpr K() {} };\nexport constexpr int rd(int& r) { return r; }\nexport constexpr int ri(I& r) { return r.z; }\nexport constexpr int one(I s) { return s.z; }\nexport constexpr int two(int& x, I y, int z) { return x + y.z + z; }\n']
_DD_V35 = ['export class S { public: mut int b = 2; constexpr S() {} };\nexport class K { public: mut int h = 1; mut S[3] e = {S(), S(), S()}; mut int[3] v = {1, 2, 3}; constexpr K() {} };\nexport constexpr int rd(int& r) { return r; }\n']
D35 = {
    "di_dloc_neg_ok": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -2; return p->w[i].g[1]; }'),
    "di_dloc_neg_ref": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -1; return rd(p->v[i]); }'),
    "di_dloc_neg_byv": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -1; return one(p->w[i]); }'),
    "di_dloc_neg_obj": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -1; return ri(p->w[i]); }'),
    "di_dloc_neg_bind": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -1; int& r = p->w[i].z; return r; }'),
    "di_dloc_neg8": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int8_t i = int8_t(-1); return p->v[i]; }'),
    "di_dloc_neg64": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int64_t i = -9223372036854775807; return p->v[i]; }'),
    "di_dloc_guard_n": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -1; return p->v[p->v[i]]; }'),
    "di_dloc_mix2": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -1; return two(p->v[i], p->w[0], 1); }'),
    "di_dloc_pzero_neg": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int j = 0; mut int i = -1; return p[j].w[i].z; }'),
    "di_dloc_neg_past": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int i = -1; mut int j = 5; return p->w[i].g[j]; }'),
    "di_darr_neg_ok": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -2; return p->w[i].g[1]; }'),
    "di_darr_neg_ref": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -1; return rd(p->v[i]); }'),
    "di_darr_neg_byv": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -1; return one(p->w[i]); }'),
    "di_darr_neg_obj": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -1; return ri(p->w[i]); }'),
    "di_darr_neg_bind": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -1; int& r = p->w[i].z; return r; }'),
    "di_darr_neg8": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int8_t i = int8_t(-1); return p->v[i]; }'),
    "di_darr_neg64": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int64_t i = -9223372036854775807; return p->v[i]; }'),
    "di_darr_guard_n": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -1; return p->v[p->v[i]]; }'),
    "di_darr_mix2": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -1; return two(p->v[i], p->w[0], 1); }'),
    "di_darr_pzero_neg": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int j = 0; mut int i = -1; return p[j].w[i].z; }'),
    "di_darr_neg_past": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[2] d = {S(), S()}; p = &d[1]; } mut int i = -1; mut int j = 5; return p->w[i].g[j]; }'),
    "di_dfld_neg_ok": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -2; return p->w[i].g[1]; }'),
    "di_dfld_neg_ref": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -1; return rd(p->v[i]); }'),
    "di_dfld_neg_byv": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -1; return one(p->w[i]); }'),
    "di_dfld_neg_obj": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -1; return ri(p->w[i]); }'),
    "di_dfld_neg_bind": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -1; int& r = p->w[i].z; return r; }'),
    "di_dfld_neg8": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int8_t i = int8_t(-1); return p->v[i]; }'),
    "di_dfld_neg64": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int64_t i = -9223372036854775807; return p->v[i]; }'),
    "di_dfld_guard_n": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -1; return p->v[p->v[i]]; }'),
    "di_dfld_mix2": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -1; return two(p->v[i], p->w[0], 1); }'),
    "di_dfld_pzero_neg": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int j = 0; mut int i = -1; return p[j].w[i].z; }'),
    "di_dfld_neg_past": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[0]; } mut int i = -1; mut int j = 5; return p->w[i].g[j]; }'),
    "di_dloc_pneg": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int j = -5; return p[j].b; }'),
    "di_dloc_min": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int64_t j = -9223372036854775807; return p[j].b; }'),
    "di_dloc_max": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int64_t j = 9223372036854775807; return p[j].b; }'),
    "di_dloc_pneg_in": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int j = -5; mut int i = -1; return p[j].v[i]; }'),
    "di_dloc_ppast_in": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int j = 2; mut int i = -1; return p[j].v[i]; }'),
    "di_dloc_pone_neg": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int j = 1; mut int i = -1; return rd(p[j].v[i]); }'),
    "di_dloc_ppast_byv": (_DI_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } mut int j = 2; return one(p[j].w[0]); }'),
    "dd_arr_add0": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } p = p + 0; return 1; }'),
    "dd_arr_add1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } p = p + 1; return 1; }'),
    "dd_arr_add2": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } p = p + 2; return 1; }'),
    "dd_arr_sub1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } p = p - 1; return 1; }'),
    "dd_arr_j1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } mut int j = 1; S* q = p + j; return 1; }'),
    "dd_arr_jm1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } mut int j = -1; S* q = p + j; return 1; }'),
    "dd_fld_add0": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p + 0; return 1; }'),
    "dd_fld_add1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p + 1; return 1; }'),
    "dd_fld_add2": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p + 2; return 1; }'),
    "dd_fld_add3": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p + 3; return 1; }'),
    "dd_fld_back": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p + 1; p = p - 1; return p[0].b; }'),
    "dd_fld_cadd": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p += 1; return 1; }'),
    "dd_fld_copy": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } S* q = p; return 1; }'),
    "dd_fld_dec": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p--; return 1; }'),
    "dd_fld_diff": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } S* q = p; return 1 + int(q - p); }'),
    "dd_fld_eq": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } S* q = p; if (q == p) { return 1; } return 0; }'),
    "dd_fld_in_use": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p - 1; return p[0].b; }'),
    "dd_fld_inc": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p++; return 1; }'),
    "dd_fld_ix0": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } return p[0].b; }'),
    "dd_fld_ix1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } return p[1].b; }'),
    "dd_fld_ix2": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } return p[2].b; }'),
    "dd_fld_ixm1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } return p[-1].b; }'),
    "dd_fld_j1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } mut int j = 1; S* q = p + j; return 1; }'),
    "dd_fld_jm1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } mut int j = -1; S* q = p + j; return 1; }'),
    "dd_fld_nn": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } if (p != nullptr) { return 1; } return 0; }'),
    "dd_fld_past_use": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p + 1; return p[0].b; }'),
    "dd_fld_sub1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p - 1; return 1; }'),
    "dd_fld_sub2": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut K d{}; p = &d.e[1]; } p = p - 2; return 1; }'),
    "dd_one_add1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } p = p + 1; return 1; }'),
    "dd_mem_add1": (_DD_V35, 'unsafe { mut int k = 2; mut int* p = &k; if (k == 2) { mut K d{}; p = &d.h; } p = p + 1; return 1; }'),
    "dd_arr_past_use": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } p = p + 1; return p[0].b; }'),
    "dd_arr_back": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S[3] d = {S(), S(), S()}; p = &d[1]; } p = p + 1; p = p - 1; return p[0].b; }'),
    "dd_one_ix1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } return p[1].b; }'),
    "dd_one_ix2": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } return p[2].b; }'),
    "dd_one_ixm1": (_DD_V35, 'unsafe { mut S k{}; mut S* p = &k; if (k.b == 2) { mut S d{}; p = &d; } return p[-1].b; }'),
    "dd_heap_eq": (_DD_V35, 'unsafe { mut std::unique_ptr<S> o = std::make_unique<S>(); mut S* p = &*o; o.reset(); S* q = p; if (q == p) { return 1; } return 0; }'),
}
PROGRAMS.update(D35)
# The verifier's probe sets v55*, v56, v13_names, v13_min, v53b_ref,
# v51b_more and v54b_swap (coordinator, 2026-12-20), every budget like the
# rest: verifier_corpus.json, regenerated and checked by verifier_corpus.py.
# Last in PROGRAMS, so every earlier program keeps its helper number.
import verifier_corpus as VC  # noqa: E402
PROGRAMS.update(VC.load())
# Programs main itself refuses while staging, before any engine is chosen:
# rulings.json "charge_refused_before_engine" (verifier ruling V4; each
# names its issue). Only these names.
REFUSED_BEFORE_ENGINE = json.loads((Path(__file__).parent / "rulings.json").read_text()).get(
    "charge_refused_before_engine", {})
STAGING_MESSAGE = "The procedural closure could not be staged as verified MIR."
# Native refusals accepted at every budget, each under a named owner
# decision (rulings.json "charge_accepted_refusals").
ACCEPTED_REFUSALS = json.loads((Path(__file__).parent / "rulings.json").read_text()).get(
    "charge_accepted_refusals", {})


RESOURCE_LIMIT = 4  # ConstantEvaluationFailure::ResourceLimit


def accepted_refusal(name: str, native: dict, interp: dict, k) -> bool:
    """Native refused before running, exactly as the named decision
    accepts (steps 0, failure 1, exactly the ruled message), and the
    interpreter does not complete the program: at k from its pinned step
    count up (or unlimited) it fails exactly as pinned, below it it stops on
    the step limit (reporting at most k + 1 steps: the per-instruction check
    counts the step it refuses)."""
    r = ACCEPTED_REFUSALS.get(name)
    if not r or list(native.get("exec") or ()) != r["native_exec"] \
            or list(native.get("diag") or ()) != r["native_diag"]:
        return False
    ie = list(interp.get("exec") or ())
    if k == "unlimited" or k >= r["interpreter_exec"][0]:
        return ie == r["interpreter_exec"] and list(interp.get("diag") or ()) == r["interpreter_diag"]
    return len(ie) == 5 and ie[1] == RESOURCE_LIMIT and ie[0] <= k + 1


def refusal_interpreter_holds(name: str, base: dict, messages: list[str]) -> str | None:
    """Why an accepted refusal no longer holds, from the interpreter's
    unlimited run: it completes, or fails other than as pinned."""
    r = ACCEPTED_REFUSALS[name]
    ie = list(base.get("exec") or ())
    if ie[1:2] == [0]:
        return f"the interpreter completes ({ie})"
    if ie != r["interpreter_exec"]:
        return f"the interpreter fails differently: {ie}, pinned {r['interpreter_exec']}"
    if messages != r["interpreter_messages"]:
        return f"the interpreter's messages differ: {messages[:2]}, pinned {r['interpreter_messages'][:2]}"
    return None
assert all(v["message"] == STAGING_MESSAGE for v in REFUSED_BEFORE_ENGINE.values())


def refused_before_engine(name, interp_err, aot_err, main_err, where):
    """Ruling V4: (passes, why). Neither engine makes a macro request,
    every error of both is exactly the pinned message (and they are the
    same), and main's build (None: not run) gives the same full messages."""
    if name not in REFUSED_BEFORE_ENGINE:
        return False, "not ruled"
    msg = REFUSED_BEFORE_ENGINE[name]["message"]
    for engine, err in (("interpreter", interp_err), ("aot", aot_err)):
        if "macro-request " in err:
            return False, f"{engine} made a macro request: compare it like any other row"
        errs = [x for x in err.splitlines() if "error[" in x]
        if not errs or not all(x.endswith("]: " + msg) for x in errs):
            return False, f"{engine} errors are not exactly the pinned message: {errs[:2]}"
    if full_messages(interp_err, where) != full_messages(aot_err, where):
        return False, "the engines' messages differ"
    if main_err is None:
        return False, "main's build (IBASE) was not run"
    if full_messages(main_err, where) != full_messages(interp_err, where):
        return False, (f"main's messages differ: {full_messages(main_err, where)[:2]} vs "
                       f"{full_messages(interp_err, where)[:2]}")
    return True, "refused before any engine, as main"


# Coordinator ruling (shape C, widened on ed17f89c1 to every cleanup level):
# the interpreter's destroy() reports a missing destructor body where the
# step limit falls on a destruction, at any level (replacement, payload and
# array cleanups, nested destructors). Only that exact pair of outcomes
# waits; any other difference still fails.
DESTROY_WAITING = ("interpreter destroy() hides a step limit behind the "
                   "missing-destructor message (main)")
DESTROY_MESSAGE = ("GTI-S2124: This constexpr call requires the verified MIR "
                   "execution profile. Constant destruction requires an "
                   "available source body.")


DESTROY_PROBE = 64
# `macro-native-failure failure=F detail=D site=S` (A's 2e736a5da); a
# cleanup that cannot read its destructor's receiver path reports
# ResourceLimit with detail 23 (CleanupPath) and the cleanup level as site.
NATIVE_FAILURE = re.compile(r"macro-native-failure failure=(\d+) detail=(\d+)(?: site=(\d+))?")
CLEANUP_PATH = 23


# Per-charge trace (GTI_TRACE_MACRO_CHARGES=1, agent F, final format on
# 71ebaf260): `macro-charge F B I AMOUNT KIND` for every charge in execution
# order, printed before the charge is checked (so the failing one is
# printed too). AMOUNT is signed (a negative value is a refund). Kinds
# differ between the engines (interpreter: dispatch, work; native: the
# debit's budget), and lines need not match one to one: native may debit
# several interpreter work charges of one site at once.
CHARGE_LINE = re.compile(r"^macro-charge (\d+) (\d+) (\d+) (-?\d+) (\S+)\s*$", re.M)
EXEC_STEPS = re.compile(r"^macro-execution engine=\w+ steps=(\d+) failure=(\d+)", re.M)


def charge_trace(err: str) -> list[tuple]:
    """(start, amount, (f, b, i, kind)) for each charge, start being the
    steps already spent before it (the running sum of the amounts)."""
    out, pos = [], 0
    for f, b, i, amount, kind in CHARGE_LINE.findall(err):
        n = int(amount)
        out.append((pos, n, (int(f), int(b), int(i), kind)))
        pos += n
    return out


def stop_function(trace: list) -> list[tuple]:
    """Which charge stops each budget k: charge j stops every k in
    (M, start_j + amount_j], M being the largest start + amount before it
    (a charge fails when start + amount >= k; a refund never fails). As
    [(hi, (f, b, i), kind)], k in (previous hi, hi], adjacent intervals at
    one place merged, so the same stops grouped differently compare equal."""
    out, m = [], 0
    for start, n, (f, b, i, kind) in trace:
        end = start + n
        if n > 0 and end > m:
            if out and out[-1][1] == (f, b, i):
                out[-1] = (end, (f, b, i), out[-1][2] | {kind})
            else:
                out.append((end, (f, b, i), {kind}))
            m = end
    return out


def site_proof(itrace: list, ntrace: list, budgets, isteps=None, nsteps=None) -> tuple[bool, str]:
    """The windowed sweep of a long program is a proof only if (0) the two
    unlimited traces stop every budget k at the same (f, b, i) (R2,
    verifier V11: compared per step, generalised to refunds and grouped
    debits by stop_function; nothing is normalised), (1) each trace's
    amounts add up to its engine's steps= (the trace is complete), and (2)
    every interpreter site (f, b, i, kind) that stops some budget is
    stopped by at least one swept budget k."""
    if not itrace or not ntrace:
        return False, "no charge trace (GTI_TRACE_MACRO_CHARGES): no proof"
    for name, tr, steps in (("interpreter", itrace, isteps), ("native", ntrace, nsteps)):
        total = sum(n for _, n, _ in tr)
        if steps is not None and total != steps:
            return False, f"{name} trace adds up to {total}, its execution reports steps={steps}: incomplete trace"
    si = [(hi, site) for hi, site, _ in stop_function(itrace)]
    sn = [(hi, site) for hi, site, _ in stop_function(ntrace)]
    if si != sn:
        j = next((x for x, (u, v) in enumerate(zip(si, sn)) if u != v), min(len(si), len(sn)))
        lo = si[j - 1][0] if j else 0
        return False, (f"budgets above {lo} stop at different places: interpreter {si[j:j + 3]} "
                       f"native {sn[j:j + 3]} ({len(si)}/{len(sn)} stop intervals)")
    import bisect
    ks = sorted(set(budgets))
    need, lo = {}, 0
    for start, n, (f, b, i, kind) in itrace:
        end = start + n
        if n > 0 and end > lo:
            need.setdefault((f, b, i, kind), []).append((lo, end))
            lo = end
    miss = []
    for site, spans in need.items():
        if not any((j := bisect.bisect_right(ks, a)) < len(ks) and ks[j] <= b for a, b in spans):
            miss.append(site)
    if miss:
        return False, f"{len(miss)} of {len(need)} sites in no swept window, e.g. {sorted(miss)[:3]}"
    return True, (f"all {len(need)} stopping sites charged inside the swept windows; both engines "
                  f"stop every budget at the same place ({len(si)} intervals)")


# A build's standard library root (an absolute path ending in /stdlib/):
# each build names its own, so it is written as one fixed word; the file
# under it, its line and column stay (verifier V14 finding 4).
STDLIB_ROOT = re.compile(r"(?:(?<=\s)|^)/[^\s:]*/stdlib/")


def full_messages(err: str, where) -> list[str]:
    """Every error, warning and note line, with its location, verbatim (the
    program directory written as <prog>, the stdlib root as <stdlib>): V9,
    compared with main's build."""
    return [STDLIB_ROOT.sub("<stdlib>/", x.replace(str(where), "<prog>"))
            for x in err.splitlines()
            if "error[" in x or "warning[" in x or "note:" in x]


def window_ks(steps: int, window: int, mid_windows: int) -> tuple[list[int], set[int]]:
    """The budgets a windowed sweep runs: the first and last `window`
    steps, and `mid_windows` windows of window/2 steps over the middle."""
    ks = list(range(1, steps + 2))
    mid: set[int] = set()
    if window and steps + 1 > 2 * window:
        ks = [k for k in ks if k <= window or k > steps + 1 - window]
        half = max(window // 2, 1)
        for j in range(1, mid_windows + 1):
            c = window + j * (steps + 1 - 2 * window) // (mid_windows + 1)
            mid |= set(range(max(c - half // 2, window + 1),
                             min(c + half // 2, steps + 1 - window)))
        ks = sorted(set(ks) | mid)
    return ks, mid


def ran(o: dict, engine: str) -> dict:
    """The outcome, if it is a run of `engine`; otherwise the sweep stops
    (a probe answered by another engine proves nothing)."""
    if why := L.not_run(o, engine=engine):
        raise RuntimeError(f"probe not run under {engine}: {why}")
    return o


def point_not_run(o: dict, k: int) -> str | None:
    """Why a limit point's runs are not evidence, or None: an engine that
    did not run (usage error, no trace), or a request not granted exactly k
    steps (the offset is wrong; verifier V33)."""
    # A derived interpreter record (the trace lane) is checked by the lane's
    # own real-run sample, not here.
    o = {e: v for e, v in o.items() if not v.get("derived")}
    why = [f"{e}: {w}" for e, v in o.items() if (w := L.not_run(v, engine=e))]
    why += [f"{e}: granted {v.get('budget')}, not {k}" for e, v in o.items()
            if not L.not_run(v) and v.get("budget") != k]
    for e, v in o.items():
        L.count_limit_run("charge_sweep", e,
                          not L.not_run(v, engine=e) and v.get("budget") == k)
    return "; ".join(why) or None


def traced_compile(a, where, engine, steps, log):
    """A compile with the per-step trace on (sequential callers only set
    the environment around it; the pool passes it per run)."""
    return L.compile_unit(a.gti, where, engine, steps, False, log, extra_env={ST.ENV: "1"})


def trace_lane(a, name: str, n: int, where: Path, unit, log, all_ks: list[int], ks: list[int],
               offset: int, pool, base_exec, require_k: bool = True):
    """Owner decision 2026-12-18 (options 2 and 3), as the verifier set it
    (V47): the interpreter's result at every budget in ks, derived from ONE
    recorded run at the build's default budget, and the real interpreter,
    traced, at a seeded 5% of the program's planned budgets (all_ks), its
    first and last, the first budget of each distinct (failure, message)
    the trace predicts, and every budget where an evaluation before the
    macro's would fail (never derived).

    Returns (results {k: (tuple, message text, message id)}, real
    {k: outcome}, texts {message id: text}, sampled, why-invalid). A real
    run that is untraced, whose trace disagrees with its own result, whose
    evaluation limit is not the one the mapping gives, or whose tuple or
    message differs from the derived point; one message id with two texts;
    a derived message id with no real run; a missing, malformed or
    incomplete trace; tracing that changes the result; or a compiler or
    program that changed during the lane: all make the derivation invalid."""
    macro = f"m_{n}"
    gsha, psha = S.file_sha(a.gti), ST.program_sha(where)
    default = L.default_steps(a.gti)
    _, et = traced_compile(a, where, "interpreter", None, log)
    ev, evs, why = ST.macro_evaluation(et, macro)
    if ev and base_exec is not None and tuple(base_exec) != ev["end"]:
        why.append(f"the traced run ends {ev['end']}, the untraced run {tuple(base_exec)}: "
                   "tracing changed the result")
    if ev and require_k and ST.limit_at(ev, default, offset + 1) != 1:
        why.append(f"the macro's evaluation limit {ev['limit']} at the default {default} does not "
                   f"map budget offset+k to k (offset {offset})")
    if why:
        return {}, {}, {}, [], why
    derived, forced = {}, []
    for k in ks:
        g = offset + k
        if ST.others_failing(evs, ev, default, g):
            forced.append(k)
        else:
            derived[k] = ST.derive(ev, ST.limit_at(ev, default, g))
    kset = set(ks)
    sampled = sorted({k for k in ST.sample(name, all_ks, a.sample_seed) if k in kset}
                     | set(ST.first_of_each_outcome(derived)) | set(forced))
    proof = getattr(a, "trace_proof", False)
    if proof:
        sampled = sorted(kset)   # the proof: every budget, never a sample

    def real(k):
        rc1, e1 = traced_compile(a, where, "interpreter", offset + k, log)
        o = L.outcome(L.parse(e1, unit).get(n), rc1, e1)
        if rc1 and not o["exec"] and not o["diag"]:
            o["diag"] = [l for l in e1.splitlines() if "error" in l][:1]
        ev1, _, w1 = ST.macro_evaluation(e1, macro, complete=False)
        o["trace_end"] = ev1["end"] if ev1 else None
        o["trace_message"] = ev1["message"] if ev1 else None
        o["trace_limit"] = ev1["limit"] if ev1 else None
        o["trace_why"] = w1
        o["messages"], o["rc"] = full_messages(e1, where), rc1
        if proof:
            # The proof also runs untraced (D's proof.py): tracing must not
            # change the result or the first error.
            rc2, e2 = L.compile_unit(a.gti, where, "interpreter", offset + k, False, log)
            o2 = L.outcome(L.parse(e2, unit).get(n), rc2, e2)
            if rc2 and not o2["exec"] and not o2["diag"]:
                o2["diag"] = [l for l in e2.splitlines() if "error" in l][:1]
            o["untraced"] = [list(o2["exec"]) if o2["exec"] else None, list(o2["diag"] or [])]
        return k, o
    realruns = dict(pool.map(real, sampled))
    texts: dict[int, list] = {}
    for k, o in sorted(realruns.items()):
        if k in forced:
            if proof and o["untraced"][0] is None:
                why.append(f"k={k}: the untraced run prints no macro-execution line")
            continue   # an earlier evaluation fails here: the real run stands alone
        d, msg, _ = derived[k]
        if proof:
            # Verifier V47 addendum 5, amendment 1: the proof's real result
            # is an independent observation, the UNTRACED limited run's
            # macro-execution line and its first error, never a trace line.
            d0, msg0, _ = derived[k]
            ux, ud = o["untraced"]
            if ux is None:
                why.append(f"k={k}: the untraced run prints no macro-execution line")
            elif tuple(ux) != tuple(d0):
                why.append(f"k={k}: untraced real {tuple(ux)}, derived {tuple(d0)}")
            if ux is not None and ud != ST.render(msg0, d0[1], macro):
                why.append(f"k={k}: untraced real message {ud[:1]}, rendered from {msg0}: "
                           f"{ST.render(msg0, d0[1], macro)}")
        if o["trace_why"] or o["trace_end"] is None:
            # Never an untraced real run: an untraced run may replay a
            # staged prefix (D, PR 1149), so it is not the same execution.
            why.append(f"k={k}: the real run is not traced: {(o['trace_why'] or ['no end line'])[:1]}")
            continue
        if o["exec"] and tuple(o["exec"]) != o["trace_end"]:
            why.append(f"k={k}: real macro-execution {tuple(o['exec'])}, its trace ends {o['trace_end']}")
        want_limit = ST.limit_at(ev, default, offset + k)
        if o["trace_limit"] != want_limit:
            why.append(f"k={k}: the real evaluation's limit is {o['trace_limit']}, the mapping gives {want_limit}")
        if (o["trace_end"], o["trace_message"]) != (tuple(d), msg):
            why.append(f"k={k}: real {o['trace_end']} message {o['trace_message']}, "
                       f"derived {tuple(d)} message {msg}")
        diag = list(o.get("diag") or [])
        want = ST.render(msg, d[1], macro)
        if want != diag:
            why.append(f"k={k}: real message {diag[:1]}, rendered from {msg}: {want}")
        texts.setdefault(msg, diag)
    used = {(t[1], m) for t, m, _ in derived.values()}
    if any(m == "unlisted" or ST.render(m, f, macro) is None for f, m in used):
        why.append(f"a message the trace table does not render: "
                   f"{sorted(m for f, m in used if m == 'unlisted' or ST.render(m, f, macro) is None)}")
    if ev["message"] == "unlisted":
        why.append("the unlimited run ends on an unlisted message")
    missing = sorted({m for _, m, _ in derived.values()} - set(texts), key=str)
    if missing:
        why.append(f"derived message ids with no real run: {missing}")
    if (S.file_sha(a.gti), ST.program_sha(where)) != (gsha, psha):
        why.append("the compiler or the program changed between the trace and the sampled runs")
    a._trace_hashes = (gsha, psha)
    results = {k: (tuple(t), ST.render(m, t[1], macro), m) for k, (t, m, _) in derived.items()}
    return results, realruns, texts, sampled, why


def compare_interpreter(head: Path, base: Path, base_untraced: bool = False) -> int:
    """R4: the head's interpreter equals main's own build at every budget of
    every non-text program (whole tuple and diagnostics, and the same
    request errors); a program or budget on one side only is a difference."""
    h = json.loads(Path(head).read_text())
    b = json.loads(Path(base).read_text())
    bad = 0
    for name in sorted(set(h) | set(b)):
        x, y = h.get(name), b.get(name)
        if x is None or y is None:
            print(f"{name}: only in {'base' if x is None else 'head'}")
            bad += 1
            continue
        # Verifier V33: a usage error on both sides compares equal but ran
        # nothing; so does a traced head budget with no tuple.
        unrun = [(side, k) for side, v in (("head", x), ("base", y))
                 for k, r in v.get("budgets", {}).items()
                 if len(r) > 3 and r[3] == L.USAGE_EXIT]
        unrun += [("head", k) for k, r in x.get("budgets", {}).items() if not r[0]]
        # Which engine (verifier V33): every head row must carry the
        # interpreter check and pass it; a base row that names another
        # engine is not the interpreter's either.
        unrun += [("head engine", k) for k, r in x.get("budgets", {}).items()
                  if len(r) < 5 or r[4] is not None]
        unrun += [("base engine", k) for k, r in y.get("budgets", {}).items()
                  if len(r) > 4 and r[4] is not None]
        if x.get("unlimited", [None])[0] and x.get("engine_check", "missing") is not None:
            unrun.append(("head engine", "unlimited"))
        if y.get("engine_check") is not None:
            unrun.append(("base engine", "unlimited"))
        if x.get("rc") == L.USAGE_EXIT or y.get("rc") == L.USAGE_EXIT:
            unrun.append(("unlimited", None))
        if unrun:
            print(f"{name}: {len(unrun)} budgets not run, first {unrun[0]}: blocks")
            bad += 1
            continue
        if x.get("budgets") is not None and not x.get("budgets"):
            print(f"{name}: compared 0 limit points: blocks")
            bad += 1
            continue
        if "trace" in x or "trace" in y:
            # Owner decision 2026-12-18 (option 3): one recorded run of each
            # build, compared step by step at every planned budget; the real
            # runs both builds sampled are compared whole.
            tx, ty = x.get("trace"), y.get("trace")
            if base_untraced:
                print(f"{name}: a trace lane compared as --base-untraced: blocks")
                bad += 1
                continue
            if not tx or not ty or tx.get("invalid") or ty.get("invalid"):
                print(f"{name}: {ST.INVALID} (head {None if not tx else tx.get('invalid')}, "
                      f"base {None if not ty else ty.get('invalid')}): blocks")
                bad += 1
                continue
            if tx.get("program_sha256") != ty.get("program_sha256") or not tx.get("program_sha256"):
                print(f"{name}: traced other program bytes (head {tx.get('program_sha256')}, "
                      f"base {ty.get('program_sha256')}): blocks")
                bad += 1
                continue
            if tx["seed"] != ty["seed"]:
                print(f"{name}: sampled with seeds {tx['seed']} and {ty['seed']}: blocks")
                bad += 1
                continue
            dx, dy = tx["derived"], ty["derived"]
            diff = [k for k in sorted(set(dx) | set(dy), key=int) if dx.get(k) != dy.get(k)]
            common = sorted(set(x.get("budgets", {})) & set(y.get("budgets", {})), key=int)
            rdiff = [k for k in common if x["budgets"][k] != y["budgets"][k]]
            cdiff = []
            same = [(f, x.get(f), y.get(f)) for f in ("unlimited", "errors", "rc") if x.get(f) != y.get(f)]
            if diff or rdiff or cdiff or same:
                bad += 1
                if diff:
                    k = diff[0]
                    print(f"{name}: k={k}: head {dx.get(k)} base {dy.get(k)} ({len(diff)} budgets differ)")
                elif rdiff:
                    k = rdiff[0]
                    print(f"{name}: sampled k={k}: head {x['budgets'][k]} base {y['budgets'][k]}")
                else:
                    print(f"{name}: {same[0][0]}: head {same[0][1]} base {same[0][2]}")
            continue
        if base_untraced:
            # Main prints no tuple: compare messages and exit codes at the
            # same absolute budgets; the base must carry no tuple at all.
            def strip(v):
                return {"errors": v.get("errors"), "rc": v.get("rc"),
                        "offset": v.get("offset"), "steps": v.get("steps"),
                        "budgets": {k: [b[2], b[3]] for k, b in v.get("budgets", {}).items()}}
            if (y.get("unlimited") or [None])[0] or any(b[0] for b in y.get("budgets", {}).values()):
                print(f"{name}: --base-untraced but the base has tuples")
                bad += 1
                continue
            x, y = strip(x), strip(y)
        if x == y:
            continue
        bad += 1
        for k in sorted(set(x.get("budgets", {})) | set(y.get("budgets", {})), key=int):
            if x.get("budgets", {}).get(k) != y.get("budgets", {}).get(k):
                print(f"{name}: k={k}: head {x.get('budgets', {}).get(k)} base {y.get('budgets', {}).get(k)}")
                break
        else:
            print(f"{name}: head {x.get('unlimited')} {x.get('errors')[:1]} base {y.get('unlimited')} {y.get('errors')[:1]}")
    ran = sum(1 for v in h.values() if (v.get("unlimited") or [None])[0])
    print(f"interpreter lane (charge programs): {len(h)} programs, {bad} differ, "
          f"{ran} with a request")
    if not ran:
        print("BLOCKER: no program made a request (the compiler ran nothing)")
        return 1
    return 1 if bad else 0


def ruled_stop_excuse(i, native, stop_site) -> bool:
    """A ruled (known moved-from) program: the interpreter stops at the
    ruled refusing instruction, and native completes or stops on the step
    limit (verifier V6 finding 5). Any other native outcome is a
    difference."""
    return bool(i.get("exec") and stop_site is not None
                and tuple(i["exec"][2:]) == tuple(stop_site)
                and native.get("exec") and native["exec"][1] in (0, 4))


def waiting_destroy(name, n, i, native, k=None, base=None, probe=None):
    """Shape C (destroy() hides the step limit): excused only if (1) both
    stop at the same step and (function, block, instruction), the
    interpreter with failure 1 and exactly DESTROY_MESSAGE, native with
    failure 4 and the bare limit message; (2) the budget k was really
    exhausted there: native, given more budget (up to k + DESTROY_PROBE),
    gets past that stop, i.e. the failing charge did not fit in what was
    left (verifier V2 finding 3: a native limit far below the budget is
    not excused); (3) the interpreter at the unlimited budget does not
    fail the same way (a destructor that is really missing is not
    excused). Without k, base and probe nothing is excused."""
    ie, ne = i["exec"], native["exec"]
    if not (ie and ne
            and ie[1] == 1 and ne[1] == 4
            and ie[0] == ne[0] and tuple(ie[2:]) == tuple(ne[2:])
            and list(i["diag"]) == [DESTROY_MESSAGE]
            and list(native["diag"]) == [f"GTI-S2124: The procedural macro 'm_{n}' "
                                         "exceeded the compiler's bounded evaluation limit."]):
        return False
    if k is None or base is None or probe is None:
        return False
    # The worker named exactly one failure: a resource limit on a cleanup
    # path (failure 4, detail 23), whatever the cleanup level.
    nf = native.get("native_failure") or []
    if len(nf) != 1 or nf[0][:2] != (4, CLEANUP_PATH):
        return False
    be = base.get("exec") or ()
    if (len(be) > 1 and be[1] == 1) or DESTROY_MESSAGE in (base.get("diag") or []):
        return False
    for b in range(k + 1, k + DESTROY_PROBE + 1):
        o = probe(b)
        if tuple(o["exec"] or ()) != tuple(ne):
            return True
    return False


def final_options(a) -> None:
    """Ruling V10: under --final no interpreter-bug ruling excuses a point,
    whatever the other options say."""
    if a.final:
        a.no_interpreter_bugs = True
        a.trace_lane = True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gti", type=Path)
    ap.add_argument("--out", type=Path)
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--full", action="store_true")
    ap.add_argument("--window", type=int, default=0,
                    help="for a program longer than 2*N steps, look for "
                         "charges only in its first and last N steps (text "
                         "programs repeat the same charges in between)")
    ap.add_argument("--mid-windows", type=int, default=0,
                    help="with --window, also sweep M windows of N/2 steps "
                         "spread over the middle and report any charge site "
                         "(function, block, instruction) they hold that "
                         "the end windows do not: the check that the middle "
                         "only repeats")
    ap.add_argument("--only", nargs="*")
    ap.add_argument("--unlimited-only", action="store_true",
                    help="compare only the unlimited budget in both engines")
    ap.add_argument("--final", action="store_true",
                    help="waiting points block (the final profile)")
    ap.add_argument("--no-interpreter-bugs", action="store_true",
                    help="switch off the interpreter-bug rulings (shape-C "
                    "destroy points, known-moved-from programs): every point "
                    "that still needs one is listed and blocks")
    ap.add_argument("--trace-lane", action="store_true",
                    help="owner decision 2026-12-18 (options 2 and 3): the "
                    "interpreter lane is derived from one recorded run per "
                    "program (GTI_TRACE_MACRO_STEPS), checked by real runs at a "
                    "random 5%% of the planned budgets and the first and last; "
                    "implied by --final")
    ap.add_argument("--trace-proof", action="store_true",
                    help="verifier V47 addendum 5, condition 2: with --trace-lane "
                    "--interpreter-only, the real interpreter at EVERY budget, "
                    "traced and untraced, against the derivation (the "
                    "precondition of the final trace parts)")
    ap.add_argument("--sample-seed", type=int,
                    help="with --trace-lane: the seed of the real-run sample "
                    "(required; printed and recorded)")
    ap.add_argument("--interpreter-only", action="store_true",
                    help="R4: run only the interpreter, at every budget of "
                    "every non-text program and every windowed budget of the "
                    "text programs, into report.json (compare two "
                    "compilers with --compare-interpreter)")
    ap.add_argument("--main-gti", type=Path,
                    help="main's own build (IBASE): ruling V4's rows pass only "
                    "if it gives the same messages")
    ap.add_argument("--text-window", type=int, default=284,
                    help="with --interpreter-only: the text programs run at "
                    "every budget of these windows (the charge part's "
                    "windowed sweep: --window 284 --mid-windows 2)")
    ap.add_argument("--text-mid-windows", type=int, default=2)
    ap.add_argument("--budgets-from", type=Path,
                    help="with --interpreter-only on main's own build (no "
                    "request trace): the head's report, for the same "
                    "absolute budgets")
    ap.add_argument("--base-untraced", action="store_true",
                    help="with --compare-interpreter: the base prints no "
                    "macro trace; compare messages and exit codes only")
    ap.add_argument("--compare-interpreter", type=Path, nargs=2,
                    metavar=("HEAD_REPORT", "BASE_REPORT"),
                    help="compare two --interpreter-only reports: every "
                    "program, every budget, whole tuple and diagnostics")
    ap.add_argument("--plan-out", type=Path,
                    help="measure every program's steps with the interpreter "
                    "and write the shard plan (charge_shards.py) here")
    ap.add_argument("--shard-points", type=int, default=2000,
                    help="with --plan-out: budgets per shard at most")
    ap.add_argument("--shard", metavar="PLAN:I",
                    help="run only shard I of the plan (its programs and "
                    "budget ranges); allowed with --final, whose whole sweep "
                    "is then proven by --cover")
    ap.add_argument("--cover", type=Path, nargs="+", metavar=("PLAN", "DIR"),
                    help="check that the shard reports in DIR... are the whole "
                    "sweep of PLAN exactly once")
    ap.add_argument("--cover-interpreter", type=Path, nargs="+", metavar=("PLAN", "DIR"),
                    help="--cover for --interpreter-only shard reports")
    a = ap.parse_args()
    for flag, val in (("--cover", a.cover), ("--cover-interpreter", a.cover_interpreter)):
        if val:
            if len(val) < 2:
                ap.error(f"{flag} needs PLAN and at least one DIR")
            why = S.cover(val[0], val[1:], PROGRAMS, flag == "--cover-interpreter",
                          trace_seed=a.sample_seed)
            for w in why:
                print(f"BLOCKER: {w}")
            if not why:
                for line in S.statement(json.loads(val[0].read_text())):
                    print(line)
                if a.sample_seed is not None:
                    plan_ = json.loads(val[0].read_text())
                    shas = {}
                    for d in val[1:]:
                        for nm, r in json.loads((d / "report.json").read_text()).items():
                            if r.get("trace"):
                                shas[nm] = r["trace"]["program_sha256"]
                    print(f"trace lane: compiler sha256 {plan_['gti_sha256']}; program bytes sha256 "
                          f"{ST.programs_digest(shas)} over {len(shas)} programs")
                    print(f"trace lane: every interpreter tuple derived from one recorded run per "
                          f"program, real-run sample seed {a.sample_seed} (owner decision 2026-12-18); "
                          f"diagnostics: a derived point's message is its overrunning charge's message "
                          f"id, whose text is read from a real run of the same id (one real run per "
                          f"distinct failure and message in each program; one id with two texts "
                          f"blocks); locations and notes are compared only on the real runs and the "
                          f"unlimited run")
            print(f"shard coverage: {'blocks' if why else 'whole sweep exactly once'}")
            return 1 if why else 0
    if a.compare_interpreter:
        return compare_interpreter(*a.compare_interpreter, base_untraced=a.base_untraced)
    if a.gti is None or a.out is None:
        ap.error("--gti and --out are required")
    if a.only and (unknown := sorted(set(a.only) - set(PROGRAMS))):
        # A name that matches nothing would otherwise sweep nothing and
        # report clean.
        print(f"charge sweep: unknown programs {unknown[:5]}: blocks")
        return 1
    final_options(a)
    if a.plan_out:
        return write_plan(a)
    if a.trace_proof and not (a.trace_lane and a.interpreter_only):
        print("charge sweep: --trace-proof needs --trace-lane --interpreter-only: blocks")
        return 1
    if a.trace_proof and a.sample_seed is None:
        a.sample_seed = 0   # every budget is run: no sample to seed
    if a.trace_lane and a.sample_seed is None and not a.compare_interpreter:
        print("charge sweep: the trace lane needs --sample-seed (recorded with the sample): blocks")
        return 1
    if a.trace_lane and a.sample_seed is not None:
        print(f"charge sweep: trace lane, real-run sample seed {a.sample_seed}", flush=True)
    shard, plan_sha, gti_sha = None, None, None
    if a.shard:
        pf, _, idx = a.shard.rpartition(":")
        plan = json.loads(Path(pf).read_text())
        plan_sha, gti_sha = S.file_sha(Path(pf)), S.file_sha(a.gti)
        if why := S.check_plan(plan, PROGRAMS):
            print(f"charge sweep: the plan is not the whole sweep: {why[:3]}: blocks")
            return 1
        if not a.budgets_from and plan["gti_sha256"] != gti_sha:
            # Main's lane (--budgets-from) runs main's build on the head's
            # budgets; every other shard runs the plan's compiler.
            print("charge sweep: the plan was measured with another compiler: blocks")
            return 1
        if not idx.isdigit() or int(idx) >= len(plan["shards"]):
            print(f"charge sweep: no shard {idx!r} in the plan: blocks")
            return 1
        shard = (int(idx), plan["shards"][int(idx)], plan["steps"], plan["policy"])
    if a.final and (a.only or a.unlimited_only or a.window):
        print("charge sweep: --final needs every program at every budget "
              "(no --only, --unlimited-only or --window): blocks")
        return 1
    log = a.out / "log.txt"
    a.out.mkdir(parents=True, exist_ok=True)
    report, bad = {}, 0
    for n, (name, (decls, body)) in enumerate(PROGRAMS.items(), 1):
        if a.only and name not in a.only:
            continue
        if shard and name not in shard[1]:
            continue
        lo, hi, last = shard[1][name] if shard else (1, 10**12, True)
        helper = f"constexpr int h_{n}() {{\n  {body}\n}}"
        unit = L.Unit([n], {n: decls}, {n: helper})
        where = a.out / name
        unit.write(where, only=[n], bare=True)
        rc0, e0 = L.compile_unit(a.gti, where, "interpreter", None, False, log)
        base = L.parse(e0, unit).get(n) or {}
        budget, steps = base.get("budget"), (base.get("exec") or (0,))[0]
        if base.get("exec") is not None and (
                why := L.not_run(L.outcome(base, rc0, e0), engine="interpreter")):
            # The interpreter run every budget is measured from must be the
            # interpreter's (verifier V33).
            print(f"{name}: interpreter base run not run: {why}: blocks", flush=True)
            bad += 1
        if name in ACCEPTED_REFUSALS and not a.interpreter_only and (
                why := refusal_interpreter_holds(name, base, full_messages(e0, where))):
            # Owner decision 2026-12-17 ("The pointer forms cannot wait"): a native refusal is tolerable only
            # while the interpreter does not complete the program either.
            print(f"{name}: the accepted native refusal does not hold: {why}: blocks", flush=True)
            bad += 1
        if shard and not a.budgets_from and (steps if budget is not None and steps else None) != shard[2][name]:
            # Every shard measures the plan's step count again: a shard
            # whose program changed length sweeps another range.
            print(f"{name}: {steps if budget is not None else None} steps, the plan "
                  f"measured {shard[2][name]}: blocks", flush=True)
            bad += 1
            continue
        # An error outside the macro request (anything but GTI-S2124) means
        # the program itself is invalid: the request's own outcome is only a
        # consequence of it, so the program is reported, never swept.
        if a.interpreter_only:
            # R4 (verifier V11): the interpreter alone, at every budget of
            # every non-text program and every budget in the windows of the
            # text programs (R4 addendum condition a), to compare with
            # main's own build.
            u = L.outcome(base, rc0, e0)
            rec = {"unlimited": [u["exec"], u["diag"]],
                   "errors": full_messages(e0, where), "rc": rc0,
                   "engine_check": L.not_run(u, traced=u["exec"] is not None,
                                             engine="interpreter")}
            off = None
            if budget is not None:
                off = L.request_offset(a.gti, budget)
                rec["offset"], rec["steps"] = off, steps
            elif a.budgets_from:
                # Main's own build prints no request trace: run the same
                # absolute --constexpr-steps values the head ran.
                hr = json.loads(a.budgets_from.read_text()).get(name) or {}
                if "offset" in hr:
                    off, steps = hr["offset"], hr["steps"]
                    rec["offset"], rec["steps"] = off, steps
            if off is None and a.trace_proof:
                # The proof compares every budget: a program it cannot
                # measure is never a clean proof.
                print(f"{name}: trace proof: no budget offset (no macro-request "
                      f"budget and no --budgets-from entry): blocks", flush=True)
                bad += 1
            if off is not None:
                misgranted = []

                def irun(k):
                    rc1, e1 = L.compile_unit(a.gti, where, "interpreter", off + k, False, log)
                    o = L.outcome(L.parse(e1, unit).get(n), rc1, e1)
                    if o["budget"] is not None and o["budget"] != k:
                        misgranted.append((k, o["budget"]))
                    if o["exec"] is not None or rc1 == L.USAGE_EXIT:
                        # Traced builds only: main's build prints no trace.
                        L.count_limit_run("charge_sweep-interpreter-lane", "interpreter",
                                          o["budget"] == k and not L.not_run(o, engine="interpreter"))
                    # Element 4: why the record is not the interpreter's
                    # (None when it is, or when the build prints no trace).
                    return k, [o["exec"], o["diag"], full_messages(e1, where), rc1,
                               L.not_run(o, traced=o["exec"] is not None,
                                         engine="interpreter")]
                if shard:
                    # The plan's policy (owner decision 2026-12-18): the
                    # five sampled programs, every budget for the rest.
                    all_ks = S.planned_ks(name, steps, shard[3][name])
                else:
                    all_ks = list(window_ks(steps, a.text_window, a.text_mid_windows)[0]
                                  if name.startswith("text") else range(1, steps + 2))
                ks = [k for k in all_ks if lo <= k <= hi]
                if a.trace_lane:
                    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
                        derived, realruns, texts, sampled, why = trace_lane(
                            a, name, n, where, unit, log, all_ks, ks, off, pool,
                            u["exec"], require_k=budget is not None)
                    rec["budgets"] = {k: [list(o["exec"]) if o["exec"] else o["trace_end"],
                                          o["diag"], o["messages"], o["rc"],
                                          L.not_run(o, traced=o["exec"] is not None,
                                                    engine="interpreter")]
                                      for k, o in realruns.items()}
                    rec["trace"] = {"seed": a.sample_seed, "sampled": sampled,
                                    "gti_sha256": a._trace_hashes[0] if derived else None,
                                    "program_sha256": a._trace_hashes[1] if derived else None,
                                    # Every planned budget: the derived tuple and message
                                    # text, or the real run where nothing is derived.
                                    "derived": {**{k: [list(t), txt] for k, (t, txt, _) in derived.items()},
                                                **{k: [list(o["exec"]) if o["exec"] else o["trace_end"], o["diag"]]
                                                   for k, o in realruns.items() if k not in derived}},
                                    "forced": sorted(k for k in realruns if k not in derived),
                                    "invalid": why}
                    if a.trace_proof:
                        rec["trace"]["proof"] = {"budgets": len(sampled), "derived": len(derived),
                                                 "left_out": rec["trace"]["forced"],
                                                 "mismatches": len(why)}
                    if why:
                        print(f"{name}: {ST.INVALID}: {why[:3]}: blocks", flush=True)
                        bad += 1
                    else:
                        print(f"{name}: trace {'proof' if a.trace_proof else 'lane'}: {len(derived)} budgets derived from one "
                              f"recorded run, {len(sampled)} real (seed {a.sample_seed})", flush=True)
                else:
                    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
                        rec["budgets"] = dict(pool.map(irun, ks))
                unrun = [k for k, v in rec["budgets"].items() if v[3] == L.USAGE_EXIT]
                if misgranted:
                    print(f"{name}: {len(misgranted)} budgets not granted k, first "
                          f"(k, granted) {sorted(misgranted)[0]}: blocks", flush=True)
                    bad += 1
                if unrun:
                    # Verifier V33: two usage errors are not an equal result.
                    print(f"{name}: {len(unrun)} budgets not run (exit {L.USAGE_EXIT}), "
                          f"first k={unrun[0]}: blocks", flush=True)
                    bad += 1
            if shard:
                rec["policy"] = shard[3][name]
            report[name] = rec
            if shard and name in S.SAMPLED:
                print(f"{name}: SAMPLED under the {S.DECISION}: {len(rec.get('budgets', {}))} "
                      f"budgets in this shard", flush=True)
            print(f"{name}: interpreter {u['exec']} at {len(rec.get('budgets', {}))} budgets", flush=True)
            continue
        invalid = [x for x in e0.splitlines()
                   if "error[" in x and "GTI-S2124" not in x]
        if invalid:
            print(f"{name}: INVALID PROGRAM {invalid[:2]}")
            bad += 1
            continue
        if budget is None or not steps:
            if name in REFUSED_BEFORE_ENGINE:
                # Ruling V4: refused before any engine, as main refuses it.
                rcn, en = L.compile_unit(a.gti, where, "aot", None, False, log)
                em = (L.compile_unit(a.main_gti, where, "interpreter", None, False, log)[1]
                      if a.main_gti else None)
                ok, why = refused_before_engine(name, e0, en, em, where)
                print(f"{name}: {'refused before any engine' if ok else 'BLOCKER'}: {why}", flush=True)
                report[name] = {"refused_before_engine": ok, "why": why}
                bad += not ok
                continue
            print(f"{name}: no request ({[x for x in e0.splitlines() if 'error' in x][:2]})")
            bad += 1
            continue
        offset = L.request_offset(a.gti, budget)
        base_outcome = L.outcome(L.parse(e0, unit).get(n), rc0, e0)

        def run(k, engines):
            o = {}
            for e in engines:
                rc1, e1 = L.compile_unit(a.gti, where, e, offset + k, False, log)
                o[e] = L.outcome(L.parse(e1, unit).get(n), rc1, e1)
                if rc1 and not o[e]["exec"] and not o[e]["diag"]:
                    o[e]["diag"] = [l for l in e1.splitlines() if "error" in l][:1]
                # The worker's own failure and detail (GTI_TRACE_MACRO_UNITS).
                o[e]["native_failure"] = [tuple(int(x) for x in m if x) for m in NATIVE_FAILURE.findall(e1)]
            return k, o
        ks, mid = window_ks(steps, a.window, a.mid_windows)
        if shard:
            ks = S.planned_ks(name, steps, shard[3][name])
        ks = [k for k in ks if lo <= k <= hi]
        not_run: list[tuple] = []
        if a.window and steps + 1 > 2 * a.window:
            # A windowed program passes only with a site proof.
            traces, totals = {}, {}
            for e in ("interpreter", "aot"):
                os.environ["GTI_TRACE_MACRO_CHARGES"] = "1"
                try:
                    _, et = L.compile_unit(a.gti, where, e, None, False, log)
                finally:
                    os.environ.pop("GTI_TRACE_MACRO_CHARGES", None)
                if why := L.not_run(L.outcome(L.parse(et, unit).get(n), 0, et), engine=e):
                    # Two interpreter traces would prove the same sites.
                    print(f"{name}: site proof run not run ({e}: {why}): blocks", flush=True)
                    bad += 1
                traces[e] = charge_trace(et)
                ex = EXEC_STEPS.findall(et)
                totals[e] = int(ex[0][0]) if len(ex) == 1 else -1
            ok, why = site_proof(traces["interpreter"], traces["aot"], ks,
                                 totals["interpreter"], totals["aot"])
            print(f"{name}: site proof {'ok' if ok else 'BLOCKER'}: {why}", flush=True)
            bad += not ok
        if a.unlimited_only:
            ks = []
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            if a.full or a.unlimited_only:
                points = list(ks)
            else:
                seen = {}
                for k, o in pool.map(lambda k: run(k, ("interpreter",)), ks):
                    if why := point_not_run(o, k):
                        not_run.append((k, why))
                        continue
                    e = o["interpreter"]["exec"]
                    if e and e[0] != k:
                        # A charge spanning k: its site (function, block, instruction).
                        seen[k] = tuple(e[2:])
                inside = sorted(seen)
                if mid:
                    ends = {v for k, v in seen.items() if k not in mid}
                    new = sorted({v for k, v in seen.items() if k in mid} - ends)
                    print(f"{name}: {len(mid)} middle points, "
                          f"{sum(1 for k in seen if k in mid)} inside charges; "
                          f"sites only in the middle: {new or 'none'}", flush=True)
                # The boundary always (verifier V33: a sweep that compares
                # no limit point proves nothing).
                points = sorted(({j for k in inside for j in (k - 1, k, k + 1)}
                                 | {steps, steps + 1}) & set(range(1, steps + 2)))
            diffs, explained, waiting, refused_ok = [], 0, [], 0
            ruled = RULINGS.get(name)
            stop_site = tuple(ruled["interpreter_stop"][2:]) if ruled else None
            if a.trace_lane:
                # Owner decision 2026-12-18 (option 2): native at every
                # planned budget, the interpreter derived from one recorded
                # run and run for real at the sample.
                all_ks = (S.planned_ks(name, steps, shard[3][name]) if shard
                          else list(range(1, steps + 2)))
                derived, realruns, texts, sampled, twhy = trace_lane(
                    a, name, n, where, unit, log, all_ks, points, offset, pool,
                    base.get("exec"))
                report_trace = {"seed": a.sample_seed, "sampled": sampled,
                                "gti_sha256": a._trace_hashes[0] if derived else None,
                                "program_sha256": a._trace_hashes[1] if derived else None,
                                "derived": len(derived), "invalid": twhy}
                if twhy:
                    print(f"{name}: {ST.INVALID}: {twhy[:3]}: blocks", flush=True)
                    bad += 1
                    results = []
                else:
                    print(f"{name}: trace lane: {len(derived)} budgets derived from one "
                          f"recorded run, {len(sampled)} real (seed {a.sample_seed})", flush=True)
                    results = []
                    for k, o in pool.map(lambda k: run(k, ("aot",)), points):
                        if k in realruns:
                            o["interpreter"] = realruns[k]
                        else:
                            t, txt, _ = derived[k]
                            o["interpreter"] = {"exec": tuple(t), "diag": list(txt),
                                                "budget": k, "derived": True}
                        results.append((k, o))
            else:
                results = pool.map(lambda k: run(k, ("interpreter", "aot")), points)
            for k, o in results:
                i, n_ = o["interpreter"], o["aot"]
                if why := point_not_run(o, k):
                    # A usage error or a missing trace on both sides is not
                    # "equal" (verifier V33).
                    not_run.append((k, why))
                    continue
                if (i["exec"], i["diag"]) != (n_["exec"], n_["diag"]):
                    if not a.no_interpreter_bugs and waiting_destroy(
                            name, n, i, n_, k, base_outcome,
                            lambda b: ran(run(b, ("aot",))[1]["aot"], "aot")):
                        waiting.append(k)
                        print(f"{name}: excused ({DESTROY_WAITING}) k={k}: interpreter "
                              f"{i['exec']} {i['diag'][:1]} native {n_['exec']} "
                              f"{n_['diag'][:1]}", flush=True)
                        continue
                    # Native must complete or stop on the step limit there
                    # (verifier V6 finding 5); any other native failure is a
                    # difference.
                    if ruled and not a.no_interpreter_bugs and ruled_stop_excuse(i, n_, stop_site):
                        # The interpreter is at the refusing instruction.
                        explained += 1
                        print(f"{name}: excused ({RULINGS[name]['require']}, refusing instruction) "
                              f"k={k}: interpreter {i['exec']} {i['diag'][:1]} native "
                              f"{n_['exec']} {n_['diag'][:1]}", flush=True)
                        continue
                    if accepted_refusal(name, n_, i, k):
                        refused_ok += 1
                        continue
                    diffs.append({"k": k, "interpreter": [i["exec"], i["diag"][:1]],
                                  "native": [n_["exec"], n_["diag"][:1]]})
            # The unlimited budget in both engines. The swept budgets stop at
            # the interpreter's own step count + 1, so without this a native
            # run that goes past an interpreter refusal (native-accepts) or
            # fails elsewhere would never be compared. Ruled programs compare
            # their final outcome in check_ruling. Once per program: in the
            # shard that holds its last budget.
            if not ruled and last:
                i = L.outcome(L.parse(e0, unit).get(n), rc0, e0)
                rcn, en = L.compile_unit(a.gti, where, "aot", None, False, log)
                n_ = L.outcome(L.parse(en, unit).get(n), rcn, en)
                if rcn and not n_["exec"] and not n_["diag"]:
                    n_["diag"] = [l for l in en.splitlines() if "error" in l][:1]
                why = [f"{e}: {w}" for e, v in (("interpreter", i), ("aot", n_))
                       if (w := L.not_run(v, engine=e))]
                if why:
                    not_run.append(("unlimited", "; ".join(why)))
                elif (i["exec"], i["diag"]) != (n_["exec"], n_["diag"]) and accepted_refusal(name, n_, i, "unlimited"):
                    refused_ok += 1
                elif (i["exec"], i["diag"]) != (n_["exec"], n_["diag"]):
                    diffs.append({"k": "unlimited", "interpreter": [i["exec"], i["diag"][:1]],
                                  "native": [n_["exec"], n_["diag"][:1]]})
        limit_points = [k for k in points if k not in {p for p, _ in not_run}]
        report[name] = {"steps": steps, "final": base.get("exec"),
                        "points": len(limit_points), "diffs": diffs, "waiting": waiting,
                        "not_run": not_run, "ks": sorted(points), "range": [lo, hi, last]}
        if a.trace_lane and steps and budget is not None and not a.unlimited_only:
            report[name]["trace"] = report_trace
        if shard:
            report[name]["policy"] = shard[3][name]
            if name in S.SAMPLED:
                print(f"{name}: SAMPLED under the {S.DECISION}: {len(points)} budgets in "
                      f"this shard ({lo}..{hi} of 1..{steps + 1})", flush=True)
        if not_run:
            print(f"{name}: {len(not_run)} runs did not run, first {not_run[0]}: blocks",
                  flush=True)
            bad += 1
        if not a.unlimited_only and not limit_points:
            print(f"{name}: compared 0 limit points: blocks", flush=True)
            bad += 1
        if waiting:
            print(f"{name}: {len(waiting)} points waiting at k={waiting} ({DESTROY_WAITING})"
                  + (" -- BLOCKS under --final" if a.final else ""), flush=True)
            bad += a.final
        if ruled and not last:
            pass
        elif ruled and a.no_interpreter_bugs:
            print(f"{name}: needs interpreter fix (known moved-from ruling): blocks", flush=True)
            bad += 1
        elif ruled:
            ok, why = check_ruling(a, name, n, unit, where, log, base)
            report[name]["ruling"] = {"ok": ok, "detail": why, "explained": explained}
            print(f"{name}: ruled {'ok' if ok else 'CHANGED'} ({RULINGS[name]['require']}): "
                  f"{why}; {explained} points at the refusing instruction", flush=True)
            bad += not ok
        if name in ACCEPTED_REFUSALS:
            report[name]["accepted_refusal"] = refused_ok
            print(f"{name}: native refusal accepted ({ACCEPTED_REFUSALS[name]['decision']}) "
                  f"at {refused_ok} points", flush=True)
        bad += bool(diffs)
        print(f"{name}: final {base.get('exec')} compared {len(limit_points)} points, "
              f"{len(diffs)} differ", flush=True)
        for d in diffs:
            print("   ", json.dumps(d)[:300], flush=True)
    (a.out / "report.json").write_text(json.dumps(report, indent=1))
    if a.trace_proof:
        # Verifier V47 addendum 5, amendment 2: what the precondition
        # records. A program the proof could not measure has no entry and
        # makes the proof not clean.
        here = Path(__file__).resolve().parent
        per = {nm: (r.get("trace") or {}).get("proof") for nm, r in report.items()}
        asked = sorted(a.only or [])
        proof = {"gti_sha256": S.file_sha(a.gti),
                 "tools_sha256": {f: S.file_sha(here / f)
                                  for f in ("charge_sweep.py", "step_trace.py", "lifetimes.py")},
                 "programs": asked,
                 "per_program": per,
                 "budgets": sum(v["budgets"] for v in per.values() if v),
                 "left_out": {nm: v["left_out"] for nm, v in per.items() if v and v["left_out"]},
                 "clean": bad == 0 and bool(asked) and sorted(per) == asked
                          and all(v and v["mismatches"] == 0 and v["budgets"] > 0 for v in per.values())}
        (a.out / "proof.json").write_text(json.dumps(proof, indent=1))
        print(f"charge sweep: trace proof {'clean' if proof['clean'] else 'NOT clean'}: "
              f"{len(per)} programs, {proof['budgets']} budgets, "
              f"{sum(map(len, proof['left_out'].values()))} left out (another evaluation fails first)",
              flush=True)
        if not proof["clean"]:
            bad += 1
    if not report:
        print("charge sweep: no program ran: blocks")
        return 1
    # Native requests the host could not run (A's 864d3ad0e), over every
    # compile of the sweep: each is not a run, and the gate needs 0.
    print(f"charge sweep: {L.H.counts()}{': blocks' if L.HOST_SEEN else ''}")
    bad = bad or bool(L.HOST_SEEN)
    print("charge sweep:", "differences" if bad else "clean")
    if shard:
        (a.out / "shard.json").write_text(json.dumps({
            "shard": shard[0], "plan_sha256": plan_sha,
            "gti_sha256": gti_sha, "clean": not bad}))
    return 1 if bad else 0


def write_plan(a) -> int:
    """Measure each program's steps (the interpreter, unlimited) and write
    the shard plan. A program that makes no request, or whose base run is
    not the interpreter's, has no budgets: its shard reports it."""
    a.out = a.out or a.plan_out.parent
    a.out.mkdir(parents=True, exist_ok=True)
    log = a.out / "plan-log.txt"

    def measure(item):
        n, (name, (decls, body)) = item
        helper = f"constexpr int h_{n}() {{\n  {body}\n}}"
        unit = L.Unit([n], {n: decls}, {n: helper})
        where = a.out / "plan" / name
        unit.write(where, only=[n], bare=True)
        rc0, e0 = L.compile_unit(a.gti, where, "interpreter", None, False, log)
        base = L.parse(e0, unit).get(n) or {}
        steps = (base.get("exec") or (0,))[0]
        return name, (steps if base.get("budget") is not None and steps else None)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        steps = dict(pool.map(measure, enumerate(PROGRAMS.items(), 1)))
    policy = {name: S.policy_for(name) for name in steps}
    plan = {"gti_sha256": S.file_sha(a.gti), "shard_points": a.shard_points,
            "steps": steps, "policy": policy, "decision": S.DECISION,
            "shards": S.make_plan(steps, a.shard_points, policy)}
    if why := S.check_plan(plan, PROGRAMS):
        print(f"charge plan: not the whole sweep: {why[:3]}: blocks")
        return 1
    a.plan_out.write_text(json.dumps(plan, indent=1, sort_keys=True))
    total = sum(len(S.planned_ks(n, v, policy[n])) for n, v in steps.items())
    for line in S.statement(plan):
        print(line)
    print(f"charge plan: {len(PROGRAMS)} programs, {total} budgets, "
          f"{len(plan['shards'])} shards of at most {a.shard_points}; "
          f"{L.H.counts()}{': blocks' if L.HOST_SEEN else ''}")
    return 1 if L.HOST_SEEN else 0


if __name__ == "__main__":
    sys.exit(main())
