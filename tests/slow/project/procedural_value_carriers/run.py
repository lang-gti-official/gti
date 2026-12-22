"""Every way a value reaches a constant expression, against every kind of value,
in the interpreter and in native macro code.

usage: run.py GTI [--jobs N] [--shard I/N] [--only CARRIER|TYPE|CARRIER.TYPE ...]
              [--sweep N] [--all] [--list]

Without --all or --only the value types are those in CORE.

One cell is one program: one macro runs the CARRIER's body for the value TYPE.
Both engines must agree on the result, the exact steps, the failure and where it
stopped, and every diagnostic. A cell whose own source has an error is NOTCODE:
both engines report that error and nothing about native code. A cell the
interpreter cannot run is BOTHFAIL when native code fails the same way. Every
other cell must run, unless NOTCODE or BOTHFAIL below names it. KNOWN cells hold
an address in a constant, which native code still refuses: they are counted apart
and fail the test once they stop being refused. --sweep N repeats each cell at
every Nth step limit below its cost and at every limit from there to the first
that lets it finish; both engines must stop at the same instruction.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import itertools
import os
from pathlib import Path
import re
import subprocess
import sys

IMPORTS = ("import std.memory;\nimport std.string;\nimport std.string_view;\n"
           "import std.vector;\nimport std.optional;\nimport std.utility;\n"
           "import std.array;\n")

# type: (spelling, value worth 3, value worth 5, body of `int use(T& v)`)
INTS = {n: (n + "_t", f"{n}_t(3)", f"{n}_t(5)", "return int(v);")
        for n in ("int8", "uint8", "int16", "uint16", "int64", "uint64")}
TYPES = {
    "text_static": ("std::string_view<static>", '"abc"', '"abcde"',
                    'if (v == "abc") { return 3; } if (v == "abcde") { return 5; } return 90;'),
    "text": ("std::string_view", '"abc"', '"abcde"',
             'if (v == "abc") { return 3; } if (v == "abcde") { return 5; } return 90;'),
    "label": ("Label", 'Label("abc", 0)', 'Label("abcd", 1)', "return v.score();"),
    "string": ("std::string", 'std::string("abc")', 'std::string("abcde")',
               'if (v.view() == "abc") { return 3; } if (v.view() == "abcde") { return 5; } return 90;'),
    "char": ("char", "'c'", "'e'", "return v == 'c' ? 3 : v == 'e' ? 5 : 90;"),
    "bool": ("bool", "true", "false", "return v ? 3 : 5;"),
    "float": ("float", "3.0f32", "5.0f32", "return int(v);"),
    "double": ("double", "3.0f64", "5.0f64", "return int(v);"),
    "int": ("int", "3", "5", "return v;"),
    **INTS,
    "pointer": ("const int*", "&three", "&five", "unsafe { return *v; }"),
    "plain": ("Plain", "Plain(3)", "Plain(5)", "return v.n;"),
    "empty": ("Empty", "Empty()", "Empty()", "return 3;"),
    "cleanup": ("Owner", "Owner(3)", "Owner(5)", "return int(v.items.size());"),
    "array": ("int[2]", "{1, 2}", "{1, 4}", "return v[0] + v[1];"),
    "texts": ("std::string_view<static>[2]", '{"a", "bc"}', '{"ab", "cde"}',
              "return int(v[0].size() + v[1].size());"),
    "enum": ("Color", "Color::red", "Color::blue", "return v == Color::red ? 3 : 5;"),
    "payload": ("Pay", "Pay::num(3)", "Pay::word(\"abcde\")",
                "switch (v) { case Pay::num(auto& n): return n; case Pay::word(auto& w): return int(w.size()); }"),
    "optional": ("std::optional<int>", "std::optional<int>(3)", "std::optional<int>(5)", "return *v;"),
    "optional_text": ("std::optional<std::string_view<static>>",
                      'std::optional<std::string_view<static>>("abc")',
                      'std::optional<std::string_view<static>>("abcde")', "return int((*v).size());"),
    "vector": ("std::vector<int>", "ints(3)", "ints(5)", "return int(v.size());"),
    "unique": ("std::unique_ptr<int>", "std::make_unique<int>(3)", "std::make_unique<int>(5)", "return *v;"),
}
MOVE_ONLY = {"string", "cleanup", "optional", "optional_text", "vector", "unique"}
CORE = {"text_static", "label", "string", "bool", "float", "pointer", "cleanup", "array"}
ONLY_THREE = {"empty"}  # both values are worth 3

PRELUDE = '''class Label { mut std::string_view<static> text; mut int extra; public:
  constexpr Label(std::string_view<static> t, int e) : text(t), extra(e) {}
  constexpr int score() { return int(this.text.size()) + this.extra; } };
class Plain { public: mut int n; constexpr Plain(int a) : n(a) {} };
class Empty { public: constexpr Empty() {} };
constexpr std::vector<int> ints(int n) { mut std::vector<int> v{}; for (mut int i = 0; i < n; i++) { v.push_back(i); } return v; }
class Owner { public: mut std::vector<int> items; constexpr Owner(int n) : items(ints(n)) {} };
enum class Color { red, blue };
enum class Pay { num(int n), word(std::string_view<static> w) };
constexpr T pass<T>(T v) { return v; }
'''
# T, A (worth 3) and B (worth 5) are replaced; `use` measures a value.
SETUP = "mut int three = 3; mut int five = 5; mut int k = 1; "
E = "enum class E { v(T v), n(int n) };\n"
NEST = E + "enum class F { e(E e), n(int n) };\n"
MANY = "enum class E { v(int before, T v, T w), n(int n) };\n"
HOLD = "class Hold { public: mut T v; mut int n = 1; constexpr Hold(T a) : v(std::move(a)) {} };\n"
GETS = HOLD.replace("}\n", "").replace("};\n", "constexpr T& get() { return this.v; } constexpr T& other() { return this.get(); } };\n")
ROW = "class Row { public: mut E e; constexpr Row(E x) : e(std::move(x)) {} };\n"
SW = " switch (%s) { case E::v(%s): return %s; case E::n(auto& n): return n; }"


def sw(subject, pattern, value):
    return SW % (subject, pattern, value)


# carrier: (declarations, body, function from the two values to the answer)
a, b, both = (lambda x, y: x), (lambda x, y: y), (lambda x, y: x + y)
CARRIERS = {
    # payload fields
    "enum_value": (E, "E e = E::v(A);" + sw("e", "t", "use(t)"), a),
    "enum_untaken": (E, "E e = E::n(7);" + sw("e", "t", "use(t)"), lambda x, y: 7),
    "enum_ref": (E, "E e = E::v(A);" + sw("e", "auto& t", "use(t)"), a),
    "enum_mut_ref": (E, "mut E e = E::v(A); switch (e) { case E::v(mut auto& t): { t = B; break; } case E::n(auto& n): return n; }" + sw("e", "auto& t", "use(t)"), b),
    "enum_unused": (E, "E e = E::v(A);" + sw("e", "t", "8"), lambda x, y: 8),
    "enum_ignored": (E, "E e = E::v(A);" + sw("e", "_", "8"), lambda x, y: 8),
    "enum_moved": (E, "mut E e = E::v(A);" + sw("std::move(e)", "t", "use(t)").replace("auto& n", "n"), a),
    "enum_many": (MANY, "E e = E::v(1, A, B); switch (e) { case E::v(p, t, u): return p + use(t) + 2 * use(u); case E::n(auto& n): return n; }", lambda x, y: 1 + x + 2 * y),
    "enum_nested": (NEST, "F f = F::e(E::v(A)); switch (f) { case F::e(auto& e):" + sw("e", "t", "use(t)") + " case F::n(auto& n): return n; }", a),
    "enum_parameter": (E + "constexpr int take(E& e) {" + sw("e", "t", "use(t)") + " }\n", "E e = E::v(A); return take(e);", a),
    "enum_pointer": (E + "constexpr int take(const E* e) { unsafe {" + sw("*e", "t", "use(t)") + " } }\n", "E e = E::v(A); unsafe { return take(&e); }", a),
    "enum_pointer_ref": (E + "constexpr int take(const E* e) { unsafe {" + sw("*e", "auto& t", "use(t)") + " } }\n", "E e = E::v(A); unsafe { return take(&e); }", a),
    "enum_returned": (E + "constexpr E make(T v) { return E::v(std::move(v)); }\n", "E e = make(A);" + sw("e", "t", "use(t)"), a),
    "enum_result": (E + "constexpr T out(E e) { switch (std::move(e)) { case E::v(t): return t; case E::n(n): return A; } }\n".replace("return A", "return pass<T>(A)"), "return use(out(E::v(B)));", b),
    "enum_copied": (E, "E e = E::v(A); switch (e) { case E::v(t): { T u = t; T w = u; return use(w); } case E::n(n): return n; }", a),
    "enum_reassigned": (E, "mut E e = E::n(1); if (k == 1) { e = E::v(B); }" + sw("e", "t", "use(t)"), b),
    "enum_loop": (E, "mut int s = 0; for (mut int i = 0; i < 3; i++) { mut E e = E::v(A); if (i == 1) { e = E::v(B); } switch (e) { case E::v(t): { s += use(t); break; } case E::n(n): { s += n; break; } } } return s;", lambda x, y: 2 * x + y),
    "enum_generic": ("enum class G<U> { v(U v), n(int n) };\n", "G<T> g = G<T>::v(A); switch (g) { case G<T>::v(t): return use(t); case G<T>::n(n): return n; }", a),
    # optional and expected
    "optional_value": ("", "std::optional<T> o = std::optional<T>(A); if (o.has_value()) { return use(o.value()); } return 0;", a),
    "optional_deref": ("", "std::optional<T> o = std::optional<T>(A); if (o) { return use(*o); } return 0;", a),
    "optional_copy": ("", "mut std::optional<T> o = std::optional<T>(A); T t = *o; return use(t);", a),
    "optional_write": ("", "mut std::optional<T> o = std::optional<T>(A); *o = B; return use(*o);", b),
    "optional_value_or": ("", "std::optional<T> o{}; std::optional<T> q = std::optional<T>(A); return use(o.value_or(B)) + use(q.value_or(B));", both),
    "optional_rvalue": ("constexpr std::optional<T> make(T v) { return std::optional<T>(std::move(v)); }\n", "T t = make(A).value(); return use(t);", a),
    "optional_reset": ("", "mut std::optional<T> o = std::optional<T>(A); o.reset(); if (o.has_value()) { return 0; } o = std::optional<T>(B); return use(*o);", b),
    "optional_empty": ("", "std::optional<T> o{}; return use(o.value());", a),
    "expected_value": ("", "expected<T, int> x = expected<T, int>(A); return use(x.value());", a),
    "expected_error": ("", "expected<int, T> x = unexpected(T_(A)); return use(x.error());", a),
    # control flow, calls and locals
    "copy": ("", "mut T t = A; T u = COPY(t); return use(u);", a),
    "move": ("", "mut T t = A; T u = std::move(t); return use(u);", a),
    "assign": ("", "mut T t = A; mut T u = B; t = COPY(u); return use(t);", b),
    "conditional": ("", "T t = A; T u = B; T w = k == 1 ? t : u; return use(w);", a),
    "conditional_text_call": ("constexpr T select(bool c, T t, T u) { if (c) { return t; } return u; }\n", "return use(select(k == 1, A, B)) + use(select(k == 2, A, B));", both),
    "return_twice": ("constexpr T one(T v) { return v; }\nconstexpr T two(T v) { return one(COPY(v)); }\n", "return use(two(A));", a),
    "generic": ("constexpr T relay<U>(T v) { return pass<T>(COPY(v)); }\n", "return use(relay<int>(A)) + use(pass<T>(B));", both),
    "reference": ("", "mut T t = A; mut T& r = t; r = B; return use(t);", b),
    "pointer": ("", "T t = A; unsafe { const T* p = &t; return use(*p); }", a),
    "pointer_write": ("", "mut T t = A; unsafe { mut T* p = &t; *p = B; } return use(t);", b),
    "constant": ("constexpr T fixed = A;\n", "return use(fixed);", a),
    "switch_result": ("constexpr T select(int k) { switch (k) { case 1: return A; default: return B; } }\n", "return use(select(1)) + use(select(2));", both),
    # class fields and elements
    "field": (HOLD, "Hold h = Hold(A); return use(h.v) + h.n;", lambda x, y: x + 1),
    "field_write": (HOLD, "mut Hold h = Hold(A); h.v = B; return use(h.v);", b),
    "field_getter": (GETS, "Hold h = Hold(A); return use(h.other());", a),
    "field_default": ("class Def { public: mut T v = A; constexpr Def() {} };\n", "Def d = Def(); return use(d.v);", a),
    "field_pointer": (HOLD, "Hold h = Hold(A); unsafe { const Hold* p = &h; return use(p->v); }", a),
    "element": ("", "T[2] x = {A, B}; return use(x[0]) + 2 * use(x[k]);", lambda x, y: x + 2 * y),
    "element_field": ("class Row { public: mut T[2] x = {A, B}; constexpr Row() {} };\n", "Row r = Row(); return use(r.x[k]);", b),
    "std_array": ("", "std::array<T, 2> x = std::array<T, 2>({A, B}); return use(x[uint64_t(k)]);", b),
    "pair": ("", "std::pair<T, int> p = std::pair<T, int>(A, 1); return use(p.first) + p.second;", lambda x, y: x + 1),
    "pair_binding": ("", "auto [t, n] = std::pair<T, int>(A, 1); return use(t) + n;", lambda x, y: x + 1),
    # vectors and owners
    "vector": ("", "mut std::vector<T> v{}; v.push_back(A); v.push_back(B); return use(v[0u64]) + 2 * use(v[1u64]);", lambda x, y: x + 2 * y),
    "vector_field": ("class Row { public: mut std::vector<T> x{}; constexpr Row() {} };\n", "mut Row r = Row(); r.x.push_back(A); r.x.push_back(B); return use(r.x[1u64]);", b),
    "vector_loop": ("", "mut std::vector<T> v{}; v.push_back(A); v.push_back(B); mut int s = 0; for (auto& t : v) { s += use(t); } return s;", both),
    "vector_pop": ("", "mut std::vector<T> v{}; v.push_back(A); v.push_back(B); v.pop_back(); return use(v.back());", a),
    "vector_optional": ("", "mut std::vector<std::optional<T>> v{}; v.push_back(std::optional<T>(A)); return use(*v[0u64]);", a),
    "vector_enum": (E, "mut std::vector<E> v{}; v.push_back(E::n(1)); v.push_back(E::v(B));" + sw("v[1u64]", "t", "use(t)"), b),
    "vector_enum_ref": (E, "mut std::vector<E> v{}; v.push_back(E::v(A)); switch (v[0u64]) { case E::v(mut auto& t): { t = B; break; } case E::n(auto& n): return n; }" + sw("v[0u64]", "auto& t", "use(t)"), b),
    "optional_enum": (E, "std::optional<E> o = std::optional<E>(E::v(A));" + sw("*o", "t", "use(t)"), a),
    "enum_optional": ("enum class E { v(std::optional<T> v), n(int n) };\n", "E e = E::v(std::optional<T>(A));" + sw("e", "auto& t", "use(*t)"), a),
    "enum_vector": ("enum class E { v(std::vector<T> v), n(int n) };\n", "mut std::vector<T> v{}; v.push_back(A); E e = E::v(std::move(v));" + sw("e", "auto& t", "use(t[0u64])"), a),
    "enum_class": (HOLD + "enum class E { v(Hold v), n(int n) };\n", "E e = E::v(Hold(A));" + sw("e", "auto& t", "use(t.v)"), a),
    "enum_array": ("enum class E { v(T[2] v), n(int n) };\n", "E e = E::v({A, B});" + sw("e", "auto& t", "use(t[k])"), b),
    "unique": (HOLD, "std::unique_ptr<Hold> p = std::make_unique<Hold>(A); return use(p->v);", a),
    "unique_enum": (E + ROW, "std::unique_ptr<Row> p = std::make_unique<Row>(E::v(A));" + sw("p->e", "t", "use(t)"), a),
    # lambdas
    "lambda_capture": ("", "T t = A; auto f = [t]() { return use(t); }; return f();", a),
    "lambda_return": ("", "auto f = [](T t) { return t; }; return use(f(A));", a),
}
# Parts selected directly from a constant's storage.
KEEP = "class Keep { public: T v = A; T[2] row = {A, B}; int n = 1; constexpr Keep() {} constexpr int measure() { return use(this.v); } };\n"
KEPT = KEEP + "constexpr Keep one = Keep();\n"
CONSTANTS = {
    "constant_element": ("constexpr T[2] all = {A, B};\n", "return use(all[0]) + 2 * use(all[k]);", lambda x, y: x + 2 * y),
    "constant_element_past": ("constexpr T[2] all = {A, B};\n", "return use(all[k + 1]);", a),
    "constant_element_negative": ("constexpr T[2] all = {A, B};\n", "return use(all[k - 2]);", a),
    "constant_grid": ("constexpr T[2][2] all = {{A, B}, {B, A}};\n", "mut int s = 0; for (mut int i = 0; i < 2; i++) { for (mut int j = 0; j < 2; j++) { s += (i + 1) * use(all[i][j]); } } return s;", lambda x, y: 3 * x + 3 * y),
    "constant_grid_past": ("constexpr T[2][2] all = {{A, B}, {B, A}};\n", "return use(all[k][k + 1]);", a),
    "constant_grid_past_row": ("constexpr T[2][2] all = {{A, B}, {B, A}};\n", "return use(all[k + 1][k]);", a),
    "constant_grid_row": ("constexpr T[2][2] all = {{A, B}, {B, A}};\n", "T[2]& row = all[k]; return use(row[k]);", a),
    "constant_field": (KEPT, "return use(one.v) + one.n;", lambda x, y: x + 1),
    "constant_field_element": (KEPT, "return use(one.row[k]);", b),
    "constant_field_element_past": (KEPT, "return use(one.row[k + 1]);", b),
    "constant_field_copy": (KEPT, "T t = one.v; return use(t);", a),
    "constant_field_reference": (KEPT, "T& t = one.row[k]; return use(t);", b),
    "constant_field_pointer": (KEPT, "unsafe { const T* p = &one.v; return use(*p); }", a),
    "constant_field_element_pointer": (KEPT, "unsafe { const T* p = &one.row[0]; return use(p[k]); }", b),
    "constant_field_element_pointer_past": (KEPT, "unsafe { const T* p = &one.row[0]; return use(p[k + 1]); }", b),
    "constant_nested": (KEEP + "class Deep { public: Keep k = Keep(); Keep[2] ks = {Keep(), Keep()}; constexpr Deep() {} };\nconstexpr Deep deep = Deep();\n", "return use(deep.k.v) + use(deep.ks[k].row[k]);", both),
    "constant_nested_method": (KEEP + "class Deep { public: Keep k = Keep(); Keep[2] ks = {Keep(), Keep()}; constexpr Deep() {} };\nconstexpr Deep deep = Deep();\n", "return deep.k.measure() + deep.ks[k].measure();", lambda x, y: 2 * x),
    "constant_objects": (KEEP + "constexpr Keep[2] all = {Keep(), Keep()};\n", "mut int s = 0; for (mut int i = 0; i < 2; i++) { s += use(all[i].v) + use(all[i].row[i]); } return s;", lambda x, y: 3 * x + y),
    "constant_objects_past": (KEEP + "constexpr Keep[2] all = {Keep(), Keep()};\n", "return use(all[k + 1].v);", a),
    "constant_static": (KEEP + "class Home { public: static constexpr Keep keep = Keep(); static constexpr T[2] all = {A, B}; };\n", "return use(Home::keep.v) + use(Home::all[k]);", both),
    "constant_untaken": (KEPT, "if (k == 2) { return use(one.v); } return 8;", lambda x, y: 8),
    "constant_enum": (E + "constexpr E one = E::v(A);\n", sw("one", "t", "use(t)"), a),
    "constant_enum_ref": (E + "constexpr E one = E::v(A);\n", sw("one", "auto& t", "use(t)"), a),
    "constant_enum_element": (E + "constexpr E[2] all = {E::n(1), E::v(B)};\n", sw("all[k]", "t", "use(t)"), b),
    "constant_enum_field": (E + "class Row { public: E e = E::v(A); constexpr Row() {} };\nconstexpr Row row = Row();\n", sw("row.e", "auto& t", "use(t)"), a),
    # a constant cannot be written, or borrowed or addressed for writing
    "constant_write_field": (KEPT, "one.v = B; return use(one.v);", b),
    "constant_write_element": (KEPT, "one.row[0] = B; return use(one.row[0]);", b),
    "constant_write_borrow": (KEPT, "mut T& t = one.row[0]; t = B; return use(one.row[0]);", b),
    "constant_write_pointer": (KEPT, "unsafe { mut T* p = &one.v; *p = B; } return use(one.v);", b),
    "constant_write_element_pointer": (KEPT, "unsafe { mut T* p = &one.row[0]; p[k] = B; } return use(one.row[1]);", b),
}
# Constants that hold addresses. Native code refuses to read them.
ONE = "constexpr T one = A;\nconstexpr const T* where = &one;\n"
HAS = "constexpr T one = A;\nclass Has { public: const T* p = &one; T t = B; constexpr Has() {} };\nconstexpr Has has = Has();\n"
KNOWN = {
    "address_pointer": (ONE, "unsafe { return use(*where); }", a),
    "address_null_test": (ONE, "return where == nullptr ? 0 : 3;", lambda x, y: 3),
    "address_untaken": (ONE, "if (k == 2) { unsafe { return use(*where); } } return 8;", lambda x, y: 8),
    "address_element": ("constexpr T[2] all = {A, B};\nconstexpr const T* where = &all[0];\n", "unsafe { return use(where[k]); }", b),
    "address_element_past": ("constexpr T[2] all = {A, B};\nconstexpr const T* where = &all[0];\n", "unsafe { return use(where[k + 1]); }", b),
    "address_field": (HAS, "unsafe { return use(*has.p); }", a),
    "address_neighbour": (HAS, "return use(has.t);", b),
    "address_field_reference": (HAS, "Has& r = has; unsafe { return use(*r.p); }", a),
    "address_reference_field": ("constexpr T one = A;\nclass Has { public: T& r; constexpr Has(T& t) : r(t) {} };\nconstexpr Has has = Has(one);\n", "return use(has.r);", a),
}
REFUSAL = ("error[GTI-S2124]: This constexpr call requires the verified MIR execution profile. "
           "Forced AOT macro execution failed: procedural host: requires verified constant storage")
# After an error in the macro's own source the interpreter may add this one.
# Native code reports the shared error alone. No other difference is accepted.
INTERPRETER_ONLY = ("error[GTI-S2124]: This constexpr call requires the verified MIR execution profile. "
                    "This operation is outside the procedural constant-execution profile.")
# Storage that stopped holding the value: the failure must be the interpreter's.
DEAD = {
    "dead_variant": (E, "mut E e = E::v(A); mut E* q = &e; switch (e) { case E::v(auto& t): { unsafe { *q = E::n(1); } return use(t); } case E::n(auto& n): return n; }", a),
    "dead_variant_pointer": (E, "mut E e = E::v(A); mut const T* p = nullptr; switch (e) { case E::v(auto& t): { unsafe { p = &t; } break; } case E::n(auto& n): return n; } e = E::n(1); unsafe { return use(*p); }", a),
    "same_variant": (E, "mut E e = E::v(A); mut const T* p = nullptr; switch (e) { case E::v(auto& t): { unsafe { p = &t; } break; } case E::n(auto& n): return n; } e = E::v(B); unsafe { return use(*p); }", b),
    "dead_scope": (E, "mut const E* p = nullptr; if (k == 1) { E e = E::v(A); unsafe { p = &e; } } unsafe {" + sw("*p", "t", "use(t)") + " }", a),
    "dead_scope_ref": (E, "mut const E* p = nullptr; if (k == 1) { E e = E::v(A); unsafe { p = &e; } } unsafe {" + sw("*p", "auto& t", "use(t)") + " }", a),
    "dead_unique": (E + ROW, "mut std::unique_ptr<Row> o = std::make_unique<Row>(E::v(A)); mut const E* p = nullptr; unsafe { p = &o->e; } o = nullptr; unsafe {" + sw("*p", "t", "use(t)") + " }", a),
    "dead_vector": (E, "mut std::vector<E> v{}; v.push_back(E::v(A)); mut const E* p = nullptr; unsafe { p = &v[0u64]; } v.clear(); unsafe {" + sw("*p", "t", "use(t)") + " }", a),
    "dead_vector_grown": (E, "mut std::vector<E> v{}; v.push_back(E::v(A)); mut const E* p = nullptr; unsafe { p = &v[0u64]; } for (mut int i = 0; i < 20; i++) { v.push_back(E::n(i)); } unsafe {" + sw("*p", "t", "use(t)") + " }", a),
    "moved_enum": (E, "mut E e = E::v(A); mut const E* p = nullptr; unsafe { p = &e; } E f = std::move(e); unsafe {" + sw("*p", "t", "use(t)") + " }", a),
    "moved_payload": (E, "mut E e = E::v(A); mut const E* p = nullptr; unsafe { p = &e; } mut int s = 0; switch (std::move(e)) { case E::v(t): { s = use(t); break; } case E::n(n): return n; } unsafe {" + sw("*p", "t", "s + use(t)") + " }", lambda x, y: 2 * x),
    "wrong_optional": ("", "mut std::optional<T> o = std::optional<T>(A); mut const T* p = nullptr; unsafe { p = &*o; } o.reset(); unsafe { return use(*p); }", a),
}
# Text whose owner changes, moves or goes away through a pointer, behind the
# borrow checker: a constant view keeps the text it was formed with. Forming a
# view from an owner that is gone fails.
VIEW = "enum class E { v(std::string_view v), n(int n) };\n"
SEEN = ' switch (e) { case E::v(t): return t == "abc" ? 3 : 90; case E::n(n): return n; }'
OWNED = 'mut std::string s = std::string("abc"); mut std::string* p = nullptr; unsafe { p = &s; } '
HELD = 'mut std::unique_ptr<std::string> o = std::make_unique<std::string>("abc"); mut std::unique_ptr<std::string>* q = nullptr; unsafe { q = &o; } '
LONG = 'std::string("a much longer text than any small buffer holds")'
TEXT_ONLY = {
    "text_owner_replaced": (VIEW, OWNED + "E e = E::v(s.view()); unsafe { *p = " + LONG + "; }" + SEEN, a),
    "text_owner_cleared": (VIEW, OWNED + "E e = E::v(s.view()); unsafe { p->clear(); }" + SEEN, a),
    "text_owner_released": (VIEW, HELD + "E e = E::v(o->view()); unsafe { *q = std::make_unique<std::string>(\"other\"); }" + SEEN, a),
    "text_owner_released_optional": ("", HELD + "std::optional<std::string_view> e = std::optional<std::string_view>(o->view()); unsafe { *q = std::make_unique<std::string>(\"other\"); } return *e == \"abc\" ? 3 : 90;", a),
    "text_from_released": (VIEW, HELD + "mut const std::string* r = nullptr; unsafe { r = &*o; } o = nullptr; unsafe { E e = E::v(r->view());" + SEEN + " }", a),
    "text_from_dead_scope": (VIEW, "mut const std::string* r = nullptr; if (k == 1) { std::string s = std::string(\"abc\"); unsafe { r = &s; } } unsafe { E e = E::v(r->view());" + SEEN + " }", a),
    "text_from_moved": (VIEW, OWNED + "std::string w = std::move(s); unsafe { E e = E::v(p->view());" + SEEN + " }", a),
    "text_narrowed": ("enum class E { v(std::string_view<static> v), n(int n) };\n",
                      'E e = E::v("xxabc"); switch (e) { case E::v(t): { mut std::string_view<static> u = t; u.remove_prefix(2u64); return use(u) + int(t.size()); } case E::n(n): return n; }', lambda x, y: 8),
    "text_index": ("enum class E { v(std::string_view<static> v), n(int n) };\n",
                   "E e = E::v(A); switch (e) { case E::v(t): return t[2] == 'c' ? 3 : 90; case E::n(n): return n; }", a),
    "text_index_past": ("enum class E { v(std::string_view<static> v), n(int n) };\n",
                        "E e = E::v(A); switch (e) { case E::v(t): return t[uint64_t(k + 2)] == 'c' ? 3 : 90; case E::n(n): return n; }", a),
}


def expected(text):
    """Lines of `carrier: types`, where * is every type."""
    return {(carrier, kind) for line in text.split("\n") if line
            for carrier, kinds in [line.split(": ")] for kind in kinds.split()}


# The language has no such program: a constant that needs cleanup, a copy of a
# value that only moves, text or a pointer that would outlive its owner.
NOTCODE = expected("""
enum_value: pointer
enum_ref: pointer
enum_mut_ref: pointer
enum_unused: pointer
enum_ignored: string pointer cleanup optional optional_text vector unique
enum_moved: pointer
enum_many: pointer
enum_nested: pointer
enum_parameter: pointer
enum_pointer: pointer
enum_pointer_ref: pointer
enum_returned: text
enum_result: pointer array texts
enum_copied: string pointer cleanup optional optional_text vector unique
enum_reassigned: pointer
enum_loop: pointer
enum_generic: pointer
optional_copy: string cleanup optional optional_text vector unique
optional_value_or: text_static text string pointer cleanup array texts optional optional_text vector unique
optional_rvalue: text_static text
conditional: string cleanup optional optional_text vector unique
conditional_text_call: text_static text pointer array texts
return_twice: text_static text pointer array texts
generic: text_static text pointer array texts
pointer: pointer array texts
pointer_write: array texts
constant: string pointer cleanup vector unique
switch_result: pointer array texts
field_getter: text_static texts optional_text
field_default: pointer
element: pointer
element_field: pointer
std_array: pointer
vector: pointer array texts
vector_field: pointer array texts
vector_loop: pointer array texts
vector_pop: pointer array texts
vector_enum: pointer
vector_enum_ref: pointer
optional_enum: pointer
enum_vector: pointer array texts
enum_array: label pointer plain empty optional optional_text
unique: text_static text array texts
unique_enum: pointer optional optional_text
lambda_capture: *
lambda_return: *
constant_element: string pointer cleanup vector unique
constant_element_past: string pointer cleanup vector unique
constant_element_negative: string pointer cleanup vector unique
constant_grid: string pointer cleanup vector unique
constant_grid_past: string pointer cleanup vector unique
constant_grid_past_row: string pointer cleanup vector unique
constant_grid_row: string pointer cleanup vector unique
constant_field: string pointer cleanup vector unique
constant_field_element: string pointer cleanup vector unique
constant_field_element_past: string pointer cleanup vector unique
constant_field_copy: string pointer cleanup optional optional_text vector unique
constant_field_reference: text_static text string pointer cleanup vector unique
constant_field_pointer: string pointer cleanup array texts vector unique
constant_field_element_pointer: string pointer cleanup array texts vector unique
constant_field_element_pointer_past: string pointer cleanup array texts vector unique
constant_nested: string pointer cleanup vector unique
constant_nested_method: string pointer cleanup vector unique
constant_objects: string pointer cleanup vector unique
constant_objects_past: string pointer cleanup vector unique
constant_static: string pointer cleanup vector unique
constant_untaken: string pointer cleanup vector unique
constant_enum: string pointer cleanup vector unique
constant_enum_ref: string pointer cleanup vector unique
constant_enum_element: string pointer cleanup vector unique
constant_enum_field: string pointer cleanup vector unique
constant_write_field: *
constant_write_element: *
constant_write_borrow: *
constant_write_pointer: *
constant_write_element_pointer: *
dead_variant: pointer
dead_variant_pointer: pointer array texts
same_variant: pointer array texts
dead_scope: pointer
dead_scope_ref: pointer
dead_unique: pointer optional optional_text
dead_vector: pointer
dead_vector_grown: pointer
moved_enum: pointer
moved_payload: pointer
wrong_optional: pointer array texts
""")
# The interpreter fails where the program reads an ended, moved or missing value.
BOTHFAIL = expected("""
optional_empty: *
constant_element_past: text_static text label char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty array texts enum payload optional optional_text
constant_element_negative: text_static text label char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty array texts enum payload optional optional_text
constant_grid_past: text_static text label char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty array texts enum payload optional optional_text
constant_grid_past_row: text_static text label char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty array texts enum payload optional optional_text
constant_field_element_past: text_static text label char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty array texts enum payload optional optional_text
constant_field_element_pointer_past: text_static text label char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty enum payload optional optional_text
constant_objects_past: text_static text label char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty array texts enum payload optional optional_text
dead_variant: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup array texts enum payload optional optional_text vector unique
dead_variant_pointer: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup enum payload optional optional_text vector unique
dead_scope: string cleanup vector unique
dead_scope_ref: string cleanup vector unique
dead_unique: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup array texts enum payload vector unique
dead_vector: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup array texts enum payload optional optional_text vector unique
dead_vector_grown: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup array texts enum payload optional optional_text vector unique
moved_enum: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup array texts enum payload optional optional_text vector unique
moved_payload: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup array texts enum payload optional optional_text vector unique
wrong_optional: text_static text label string char bool float double int int8 uint8 int16 uint16 int64 uint64 plain empty cleanup enum payload optional optional_text vector unique
text_from_released: *
text_from_dead_scope: *
text_from_moved: *
text_index_past: *
""")


def expectation(carrier, kind):
    if carrier in KNOWN:
        return "KNOWN"
    return next((name for name, cells in (("NOTCODE", NOTCODE), ("BOTHFAIL", BOTHFAIL))
                 if (carrier, kind) in cells or (carrier, "*") in cells), "SAME")


def cells():
    for carrier, item in (CARRIERS | CONSTANTS | DEAD).items():
        for kind in TYPES:
            yield carrier, kind, item
    for carrier, item in TEXT_ONLY.items():
        yield carrier, "text_static", item
    for carrier, item in KNOWN.items():
        yield carrier, "int", item


def errors(lines):
    return [line for line in lines if ": error[" in line]


def ill_formed(lines):
    return any("library.gti:" in line and "error[GTI-S2124]" not in line
               for line in errors(lines))


def fill(text, kind):
    spelling, first, second, _ = TYPES[kind]
    moving = kind in MOVE_ONLY
    text = re.sub(r"COPY\(([^()]*)\)", r"std::move(\1)" if moving else r"\1", text)
    if moving:  # a field that cannot be copied out is bound by reference
        text = re.sub(r"(switch \((?!std::move)[^{]*\{ case (?:E|G<T>)::v\()(t|_|p, t, u)\)",
                      lambda m: m[1] + ", ".join(n if n == "_" else "auto& " + n for n in m[2].split(", ")) + ")", text)
    if kind == "pointer":  # a pointer field needs an initializer
        text = re.sub(r"(mut T \w+);(?= )", r"\1 = nullptr;", text)
    text = re.sub(r"\bT_\(A\)", lambda _: f"pass<{spelling}>({first})", text)
    for name, value in (("T", spelling), ("A", first), ("B", second)):
        text = re.sub(rf"(?<![<\w]){name}(?!\w)" if name != "T" else r"\bT\b",
                      lambda _: value, text)
    return text


def program(carrier, kind, item):
    declarations, body, answer = item
    spelling, _, _, measure = TYPES[kind]
    three, five = 3, 3 if kind in ONLY_THREE else 5
    text = ("export module library;\nimport std.syntax;\n" + IMPORTS + PRELUDE
            + f"constexpr int use({spelling}& v) {{ {measure} }}\n"
            + fill(declarations, kind)
            + f"constexpr int helper() {{ {SETUP}{fill(body, kind)} }}\n"
            + "export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {\n"
            + f"  if (helper() == {answer(three, five)}) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));\n"
            + '  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong value");\n}\n')
    return text


TRACE = r"macro-execution engine=\w+ (steps=\d+ failure=\d+ function=\d+ block=\d+ instruction=\d+)"


def engine(gti, directory, name, steps):
    env = dict(os.environ, GTI_MACRO_ENGINE=name, GTI_MACRO_DISABLE_REPLAY="1",
               GTI_MACRO_DISABLE_CACHE="1", GTI_TRACE_MACRO_UNITS="1")
    run = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull,
                          "--constexpr-steps", str(steps)],
                         cwd=directory, env=env, capture_output=True, text=True, timeout=300)
    used = set(re.findall(r"macro-execution engine=(\w+)", run.stderr))
    assert used <= {name}, (used, name)
    lines = [line for line in run.stderr.splitlines()
             if ": error[" in line or ": note:" in line or "internal compiler" in line.lower()]
    return re.findall(TRACE, run.stderr), run.returncode, lines


def agree(left, right):
    """The same outcome, or the same error in the macro's own source."""
    if not ill_formed(left[2]):
        return left == right
    expected = errors(left[2])
    alone = [line for line in expected if not line.endswith(INTERPRETER_ONLY)]
    return bool(left[1] and right[1] and errors(right[2]) in (expected, alone))


def exhausted(left, right):
    """The limit is below the cost of a constant's own initializer. Both engines
    report exactly that. The interpreter also reports the macro, which stopped
    at the same limit or at the missing constant; native code reports its
    refusal only when the initializer ran out inside a constructor."""
    shared, macro = [[line for line in errors(left[2]) if ("main.gti:" in line) == own]
                     for own in (False, True)]
    more = [line for line in errors(right[2]) if line not in shared]
    return bool(left[1] and right[1] and shared and left[0]
                and all("error[GTI-S2057]" in line and "exceeded the compiler's bounded" in line
                        for line in shared)
                and errors(right[2]) == shared + more
                and all(line.endswith(REFUSAL) for line in more)
                and (all(" failure=4 " in trace for trace in left[0])
                     or all(line.endswith(INTERPRETER_ONLY) for line in macro)))


def swept(gti, directory, whole, every):
    """The limits at which the engines differ from each other. A limit also
    pays for what the request spends before its macro runs, so the macro's own
    last steps run out only at limits above its cost: from there on every limit
    is compared, until one lets the request end as it does with a full budget."""
    cost = int(re.search(r"steps=(\d+)", whole[0][0])[1])
    different, last = [], None
    for limit in itertools.chain(range(1, cost, every), itertools.count(cost)):
        left, right = (engine(gti, directory, name, limit)
                       for name in ("interpreter", "aot"))
        if not agree(left, right) and not exhausted(left, right):
            different.append((limit, left, right))
        if limit >= cost and left == whole:
            break
        assert limit < cost + 1000, (directory, limit, left)
        last = left
    # One step less stopped the macro at its last step, not before it.
    reached = last and last[0] and int(re.search(r"steps=(\d+)", last[0][0])[1])
    assert last != whole and reached and cost - reached <= 1, (directory, cost, last)
    return different


def cell(gti, root, item, every=0):
    carrier, kind, data = item
    directory = root / f"{carrier}.{kind}"
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "library.gti").write_text(program(carrier, kind, data))
    (directory / "main.gti").write_text(
        'import "library.gti";\nint main() { return choose!({42}); }\n')
    left = engine(gti, directory, "interpreter", 1000000)
    right = engine(gti, directory, "aot", 1000000)
    text = "\n".join(left[2] + right[2])
    refused = [line for line in errors(right[2]) if line.endswith(REFUSAL)]
    if carrier in KNOWN:
        verdict = "KNOWN" if refused and refused == errors(right[2]) else "UNREFUSED"
    elif ill_formed(left[2]):
        verdict = "NOTCODE" if agree(left, right) else "DIFFERENT"
    elif "wrong value" in text:
        verdict = "VALUE"
    elif "procedural host:" in "\n".join(right[2]):
        verdict = "REFUSED"
    elif left != right:
        verdict = "DIFFERENT"
    elif not left[0] or "steps=2 failure=13 " in left[0][0]:
        verdict = "NOTCODE"
    else:
        verdict = "SAME" if left[1] == 0 else "BOTHFAIL"
    if every and verdict in ("SAME", "BOTHFAIL"):
        if different := swept(gti, directory, left, every):
            verdict, (_, left, right) = "DIFFERENT", different[0]
    return f"{carrier}.{kind}", verdict, left, right


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("gti")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("GTI_CASE_JOBS", "2")))
    parser.add_argument("--shard", default="1/1")
    parser.add_argument("--only", nargs="*", default=[])
    parser.add_argument("--sweep", type=int, default=0)
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--list", action="store_true")
    parser.add_argument("--work", default="cells")
    options = parser.parse_args()
    index, count = map(int, options.shard.split("/"))
    table = [c for c in cells() if options.all or options.only or c[1] in CORE]
    chosen = [c for n, c in enumerate(table) if n % count == index - 1]
    if options.only:
        chosen = [c for c in chosen
                  if c[0] in options.only or f"{c[0]}.{c[1]}" in options.only or c[1] in options.only]
    totals, bad = {}, False
    pool = ThreadPoolExecutor(options.jobs)
    for name, verdict, left, right in pool.map(
            lambda c: cell(os.path.abspath(options.gti), Path(options.work), c, options.sweep), chosen):
        totals[verdict] = totals.get(verdict, 0) + 1
        if options.list:
            print(verdict, name, left[0][0] if left[0] else (left[2] or ["?"])[0][-150:],
                  flush=True)
        if verdict != expectation(*name.split(".")):
            bad = True
            print(f"{verdict} {name}\n    interpreter {str(left)[:400]}\n    native      {str(right)[:400]}", flush=True)
    print("cells", sum(totals.values()), " ".join(f"{k}={v}" for k, v in sorted(totals.items())))
    sys.exit(bad)


main()
