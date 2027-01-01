"""Compare both macro engines on the difference of two pointers outside any
array. Each constant is its own allocation, so pointers into two constants,
or into a constant and a frame, fail to subtract in both engines, whichever
comes first; two into one constant, or into one frame, give zero.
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
constexpr int one = 3;
constexpr int two = 4;
BODY
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper() == WANTED) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong value");
}
'''
# name, helper, the value it must return (None: both engines must fail)
cases = [
    ("constants", "constexpr int helper() { unsafe { const int* a = &one; const int* b = &two; return int(b - a); } }", None),
    ("constants_reversed", "constexpr int helper() { unsafe { const int* a = &one; const int* b = &two; return int(a - b); } }", None),
    ("constant_and_local", "constexpr int helper() { int x = 1; unsafe { const int* a = &one; const int* b = &x; return int(b - a); } }", None),
    ("local_and_constant", "constexpr int helper() { int x = 1; unsafe { const int* a = &one; const int* b = &x; return int(a - b); } }", None),
    # Two locals of one frame are one allocation in the evaluator.
    ("locals", "constexpr int helper() { int x = 1; int y = 2; unsafe { const int* a = &x; const int* b = &y; return int(b - a) + 7; } }", 7),
    ("same_constant", "constexpr int helper() { unsafe { const int* a = &one; const int* b = &one; return int(b - a) + 7; } }", 7),
    ("same_local", "constexpr int helper() { int x = 1; unsafe { const int* a = &x; const int* b = &x; return int(a - b) + 7; } }", 7),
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
