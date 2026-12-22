"""Compare both macro engines on addresses of names a destructuring declaration
introduces, where a later destructuring of the same frame reuses the storage.

A pointer kept from an earlier object must be found ended, as the interpreter
finds it, never read through the new one; and a pointer to the current object
must still be read.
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
import std.utility;
BODY
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper() == WANTED) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong value");
}
'''
# name, helper, the value it must return (None: both engines must fail).
# arr_step_*: an address of a destructured array element steps through the
# whole array, up to and past its end.
cases = [
    ("loop_ptr", "constexpr int helper() { mut int s = 0; mut const int* p = nullptr; for (mut int i = 0; i < 2; i += 1) { auto [t, n] = std::pair<int, int>(i + 5, 1); if (i == 1) { unsafe { s = *p; } } unsafe { p = &t; } } return s; }", None),
    ("seq_ptr", "constexpr int helper() { mut const int* p = nullptr; { auto [t, n] = std::pair<int, int>(5, 1); unsafe { p = &t; } } { auto [u, m] = std::pair<int, int>(7, 1); unsafe { return *p; } } }", None),
    ("arr_ptr_once", "constexpr int helper() { int[2] v = {1, 2}; auto [l, r] = v; mut const int* p = nullptr; unsafe { p = &r; return *p; } }", 2),
    ("arr_step_0", "constexpr int helper() { int[4] v = {1, 2, 3, 4}; auto [a, b, d, e] = v; unsafe { const int* p = &b; return *(p + 0); } }", 2),
    ("arr_step_1", "constexpr int helper() { int[4] v = {1, 2, 3, 4}; auto [a, b, d, e] = v; unsafe { const int* p = &b; return *(p + 1); } }", 3),
    ("arr_step_2", "constexpr int helper() { int[4] v = {1, 2, 3, 4}; auto [a, b, d, e] = v; unsafe { const int* p = &b; return *(p + 2); } }", 4),
    ("arr_step_3", "constexpr int helper() { int[4] v = {1, 2, 3, 4}; auto [a, b, d, e] = v; unsafe { const int* p = &b; return *(p + 3); } }", None),
    ("arr_step_4", "constexpr int helper() { int[4] v = {1, 2, 3, 4}; auto [a, b, d, e] = v; unsafe { const int* p = &b; return *(p + 4); } }", None),
    ("loop_ref", "constexpr int helper() { mut int s = 0; for (mut int i = 0; i < 3; i += 1) { auto [t, n] = std::pair<int, int>(i + 5, 1); mut const int* p = nullptr; unsafe { p = &t; s += *p + n; } } return s; }", 21),
]
row = re.compile(r"^macro-execution engine=\S+ (steps=.*)$", re.M)


def run(engine):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1",
               GTI_COMPILER_VALIDATION="1")
    result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull],
                            capture_output=True, text=True, env=env, timeout=120)
    return (result.returncode, row.findall(result.stderr),
            [line for line in result.stderr.splitlines() if ": error[" in line])


for name, helper, value in cases:
    Path("library.gti").write_text(
        LIBRARY.replace("BODY", helper).replace("WANTED", str(value or 0)))
    interpreter, native = run("interpreter"), run("aot")
    assert interpreter == native, (name, interpreter, native)
    assert (interpreter[0] == 0) == (value is not None), (name, interpreter)
    if value is None:
        assert "wrong value" not in "\n".join(interpreter[2]), (name, interpreter)
