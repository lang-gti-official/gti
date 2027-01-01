"""Compare both macro engines where a macro's constants reach the heap limit.

The evaluator allocates each constant a request uses on its first use
(storageLocation): a step, an allocation, a step for each node of its value,
then its heap units against the request's limit (65536). Native code asks the
host to do the same (Storage::ConstantUse), so two constants just within the
limit run on both engines with the same steps, and two just beyond it fail
on both, at the same instruction and with the same message.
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
constexpr int[N] b1 = {};
constexpr int[N] b2 = {};
constexpr int helper() { return b1[3] + b2[4] + 1; }
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper() != 1) return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong value");
  return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
'''
row = re.compile(r"^macro-execution engine=\S+ (steps=\d+ .*)$", re.M)


def run(engine):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1",
               GTI_COMPILER_VALIDATION="1")
    result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull],
                            capture_output=True, text=True, env=env, timeout=120)
    return (result.returncode, row.findall(result.stderr),
            [line for line in result.stderr.splitlines()
             if ": error[" in line or "Evaluation stopped here" in line])


# Each int[N] holds N + 1 heap units: 32700 fits twice, 32768 does not.
for length, fits in (("32700", True), ("32768", False), ("40000", False)):
    Path("library.gti").write_text(LIBRARY.replace("N", length))
    interpreter, native = run("interpreter"), run("aot")
    assert interpreter == native, (length, interpreter, native)
    assert (interpreter[0] == 0) == fits, (length, interpreter)
    assert len(interpreter[1]) == 1, (length, interpreter)
    if not fits:
        assert " failure=4 " in interpreter[1][0], (length, interpreter)
        assert "wrong value" not in "\n".join(interpreter[2]), (length, interpreter)
print("ok")
