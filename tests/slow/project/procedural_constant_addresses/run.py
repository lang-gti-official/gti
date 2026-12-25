"""Compare both macro engines on constants whose values hold addresses.

Native code fills a request's copy of each such constant in on first use
(directly, or through a constant that addresses it), so every address it
reads designates its constant target: rooted, bounds-checked and read-only,
as in the interpreter. Both engines charge the same steps: a read inside a
copy charges what the evaluator's import of that part charges, and a
constant's first use allocates it against the same heap limit. The library
has two macros, so one build runs two requests: the second uses a constant
the first never did.
"""
import os
from pathlib import Path
import re
import subprocess
import sys

if not (os.environ.get("GTI_MACRO_DISABLE_CACHE") == "1" or
        re.fullmatch("[0-9a-f]{64}",
                     os.environ.get("GTI_MACRO_CACHE_NAMESPACE", ""))):
    sys.exit("run.py: set GTI_MACRO_DISABLE_CACHE=1 or a private "
             "GTI_MACRO_CACHE_NAMESPACE of 64 lowercase hex digits")

LIBRARY = '''export module library;
import std.syntax;
import std.optional;
import std.string_view;
constexpr int one = 3;
constexpr int two = 4;
constexpr int[3] T = {1, 2, 3};
constexpr const int* where = &one;
constexpr const int* pa = &T[0];
constexpr const int* pe = &T[1];
constexpr const int* pz = &T[2];
class K { public: int n = 2; int m = 5; constexpr K() {} };
constexpr K G = K();
constexpr const K* pk = &G;
constexpr const int* pf = &G.m;
constexpr const int* const* pp = &where;
class Rf { public: int& r; constexpr Rf(int& a) : r(a) {} };
constexpr Rf RG = Rf(one);
class C { public: static constexpr const int* p = &one; };
constexpr std::string_view name = "hello";
constexpr const std::string_view* pn = &name;
constexpr std::optional<const int*> op = std::optional<const int*>(&two);
enum class PP { A(const int* p), Z };
constexpr PP PG = PP::A(&two);
constexpr const int* const* late = &pz;
constexpr int rd(const int* p) { unsafe { return *p; } }
BODY
constexpr int other() { unsafe { return **late; } }
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper() == WANTED) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong value");
}
export #macro(proc) std::syntax::expr second(std::syntax::tokens input) {
  if (other() == 3) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong value");
}
'''
# name, helper body, the value it must return (None: both engines must fail)
# Element pointers into arrays of elements wider than 64 KiB, and constants
# just within and just beyond the evaluator's heap units (65536) together.
WIDE = ("class E { public: int[17000] pad = {}; mut int v = 5; constexpr E() {} };\n"
        "constexpr E[2] EA = {E(), E()};\nconstexpr const E* pw = &EA[1];\n")
HEAP = ("constexpr int[N] b1 = {};\nconstexpr int[N] b2 = {};\n"
        "constexpr const int* q1 = &b1[3];\nconstexpr const int* q2 = &b2[4];\n")
NESTED = ("class H { public: const int* p = nullptr; constexpr H(const int* a) : p(a) {} };\n"
          "class HH { public: const H* h = nullptr; constexpr HH(const H* a) : h(a) {} };\n"
          "constexpr H h1 = H(&one);\nconstexpr HH hh = HH(&h1);\n"
          "constexpr int take(Rf& r) { return r.r; }\n")
cases = [(name, "constexpr int helper() { " + body + " }", value, "") for name, body, value in [
    ("scalar", "unsafe { return *where; }", 3),
    ("copy", "unsafe { const int* p = where; return *p; }", 3),
    ("passed", "return rd(where);", 3),
    ("equal", "unsafe { return (where == &one ? 1 : 0) + (where == &two ? 2 : 0); }", 1),
    ("element", "unsafe { return *pe + *(pe + 1); }", 5),
    ("index", "unsafe { return pe[1]; }", 3),
    ("difference", "unsafe { return int(pz - pa); }", 2),
    ("to_end", "unsafe { const int* q = pa + 3; return int(q - pz); }", 1),
    ("past_end", "unsafe { const int* q = pe + 5; return *q; }", None),
    ("before_start", "unsafe { const int* q = pa - 1; return *q; }", None),
    ("across_constants", "unsafe { return int(pe - where); }", None),
    ("object", "unsafe { return pk->n + (*pk).m; }", 7),
    ("field", "unsafe { return *pf; }", 5),
    ("pointer_to_pointer", "unsafe { return **pp; }", 3),
    ("reference", "return RG.r;", 3),
    ("reference_copy", "Rf x = RG; return x.r;", 3),
    ("static_member", "unsafe { return *C::p; }", 3),
    ("text", "unsafe { return int((*pn).size()); }", 5),
    ("untaken", "mut int k = 1; if (k == 2) { unsafe { return *where; } } return k;", 1),
    ("optional", "unsafe { return op.has_value() ? *op.value() : 0; }", 4),
    ("payload_copy", "PP x = PG; switch (x) { case PP::A(p): unsafe { return *p; } case PP::Z: return 0; }", 4),
    ("target_first", "unsafe { int a = *pz; return a + **late; }", 6),
    ("holder_first", "unsafe { int a = **late; return a + *pz; }", 6),
    ("many_reads", "mut int s = 0; for (mut int i = 0; i < 4; i += 1) { unsafe { s += *where + *pe; } } return s;", 20),
    ("optional_deref", "unsafe { return op.has_value() ? **op : 0; }", 4),
]] + [
    ("nested_holder", "constexpr int helper() { unsafe { return *hh.h->p + *h1.p; } }", 6, NESTED),
    ("by_reference", "constexpr int helper() { return take(RG) + take(RG); }", 6, NESTED),
    ("wide_holder", "constexpr int helper() { unsafe { return pw->v; } }", 5, WIDE),
    ("wide_direct", "constexpr int helper() { mut E[2] b = {E(), E()}; mut E* r = &b[1]; "
     "unsafe { r->v = 3; return b[1].v + int(r - &b[0]); } }", 4, WIDE),
    ("heap_within", "constexpr int helper() { unsafe { return *q1 + *q2 + 1; } }", 1,
     HEAP.replace("N", "32700")),
    ("heap_beyond", "constexpr int helper() { unsafe { return *q1 + *q2 + 1; } }", None,
     HEAP.replace("N", "32768")),
]
row = re.compile(r"^macro-execution engine=\S+ (steps=\d+ .*)$", re.M)


def run(engine):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1",
               GTI_COMPILER_VALIDATION="1")
    result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull],
                            capture_output=True, text=True, env=env, timeout=120)
    return (result.returncode, row.findall(result.stderr),
            [line for line in result.stderr.splitlines() if ": error[" in line])


for name, helper, value, declarations in cases:
    Path("library.gti").write_text(
        LIBRARY.replace("BODY", declarations + helper).replace("WANTED", str(value or 0)))
    interpreter, native = run("interpreter"), run("aot")
    # Two requests in every build: choose, then second.
    assert len(interpreter[1]) == 2 or value is None, (name, interpreter)
    assert interpreter == native, (name, interpreter, native)
    assert (interpreter[0] == 0) == (value is not None), (name, interpreter)
    if value is None:
        assert "wrong value" not in "\n".join(interpreter[2]), (name, interpreter)
