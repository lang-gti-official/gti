"""Every way a value reaches a constant expression, against every kind of value,
in the interpreter and in native macro code.

usage: run.py GTI [--jobs N] [--shard I/N] [--only CARRIER|TYPE|CARRIER.TYPE ...]
              [--sweep N] [--all] [--list]

Without --all or --only the value types are those in CORE.

One cell is one program: one macro runs the CARRIER's body for the value TYPE.
Both engines must agree on the result, the exact steps, the failure and where it
stopped, and every diagnostic. A cell the frontend rejects, before any macro runs,
is listed as NOTCODE. A cell the interpreter cannot run is BOTHFAIL when native
code fails the same way. Both sets are pinned below, so a cell cannot silently
stop testing anything. --sweep N repeats each cell at every Nth step limit below
its cost, where both engines must stop at the same instruction.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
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
    "float": ("float", "3.0f", "5.0f", "return int(v);"),
    "double": ("double", "3.0", "5.0", "return int(v);"),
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


def cells():
    for carrier, item in (CARRIERS | DEAD).items():
        for kind in TYPES:
            yield carrier, kind, item
    for carrier, item in TEXT_ONLY.items():
        yield carrier, "text_static", item


def fill(text, kind):
    spelling, first, second, _ = TYPES[kind]
    moving = kind in MOVE_ONLY
    text = re.sub(r"COPY\(([^()]*)\)", r"std::move(\1)" if moving else r"\1", text)
    if moving:  # a field that cannot be copied out is bound by reference
        text = re.sub(r"(switch \((?!std::move)[^{]*\{ case (?:E|G<T>)::v\()(t|_|p, t, u)\)",
                      lambda m: m[1] + ", ".join(n if n == "_" else "auto& " + n for n in m[2].split(", ")) + ")", text)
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


def swept(gti, directory, cost, every):
    """The limits at which the engines differ. A limit also covers what the
    request spends before its macro runs, so the last few may let it finish."""
    return [(limit, left, right) for limit in range(1, cost + 1, every)
            for left, right in [[engine(gti, directory, name, limit)
                                 for name in ("interpreter", "aot")]]
            if left != right]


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
    if "wrong value" in text:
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
        cost = int(re.search(r"steps=(\d+)", left[0][0])[1])
        if different := swept(gti, directory, cost, every):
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
        if verdict in ("VALUE", "REFUSED", "DIFFERENT"):
            bad = True
            print(f"{verdict} {name}\n    interpreter {str(left)[:400]}\n    native      {str(right)[:400]}", flush=True)
    print("cells", sum(totals.values()), " ".join(f"{k}={v}" for k, v in sorted(totals.items())))
    sys.exit(bad)


main()
