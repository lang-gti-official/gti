"""A native refusal and the other errors of the build.

usage: run.py GTI

Native macro code refuses a program it has no form for. The refusal is reported
when it is the only problem and when the other errors lie elsewhere. It is left
out only when a reported error lies in a declaration the macro's program uses,
because that error is the cause. The build fails in every case.

REFUSED needs any program that native code refuses and the interpreter runs. Once
native code runs this one, put another in its place.
"""
import os
from pathlib import Path
import re
import subprocess
import sys

HEAD = "export module library;\nimport std.syntax;\nimport std.string_view;\nimport std.optional;\n"
MACRO = '''export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper() == 3) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong");
}
'''
# Native code checks every reachable instruction before it runs; the
# interpreter fails only at one it reaches. A comma whose value is text has no
# native form, and this one is on a branch that never runs.
PRELUDE = "import std.string_view;\n"
REFUSED = ("constexpr int helper() { mut int k = 0; if (k == 5) { "
           "std::string_view b = (k = 1, \"abc\"); return int(b.size()); } return 3; }\n")
MAIN = 'import "library.gti";\nint main() { return choose!({42}); }\n'
BROKEN = "int broken() { return missing; }\n"

UNDEFINED = "[GTI-S2001]: Undefined name 'missing'."
ASSERTION = "[GTI-S2079]: Static assertion failed. elsewhere"
PROFILE = "[GTI-S2124]: This constexpr call requires the verified MIR execution profile. "
REFUSAL = ("[GTI-S2124]: The native macro engine does not support procedural macro 'choose': "
           "procedural host: unsupported text producer")
# The interpreter alone adds this after some errors in the macro's source.
OUTSIDE = PROFILE + "This operation is outside the procedural constant-execution profile."

# name: (library, main, the interpreter's errors, the native engine's errors)
CASES = {
    "only the refusal": (PRELUDE + REFUSED + MACRO, MAIN, [], [REFUSAL]),
    "error after the macro": (
        PRELUDE + REFUSED + MACRO + BROKEN, MAIN, [UNDEFINED], [UNDEFINED, REFUSAL]),
    "error in the caller": (
        PRELUDE + REFUSED + MACRO, MAIN + BROKEN, [UNDEFINED], [REFUSAL, UNDEFINED]),
    "error between two used declarations": (
        PRELUDE + 'static_assert(1 == 2, "elsewhere");\n' + REFUSED + MACRO, MAIN,
        [ASSERTION], [ASSERTION, REFUSAL]),
    "error right after a used function": (
        PRELUDE + REFUSED + 'static_assert(1 == 2, "elsewhere");\n' + MACRO, MAIN,
        [ASSERTION], [ASSERTION, REFUSAL]),
    "error in an unused class": (
        PRELUDE + REFUSED + 'class Other { public: static_assert(1 == 2, "elsewhere"); };\n' + MACRO,
        MAIN, [ASSERTION], [ASSERTION, REFUSAL]),
    "error in a used field": (
        "class Box<T> { public: mut T v = T(); constexpr Box() {} };\n"
        "constexpr int helper() { Box<int> b = Box<int>(); return b.v + 3; }\n" + MACRO, MAIN,
        ["[GTI-S2029]: Generic default construction of 'T' requires the "
         "default-initialization capability."]),
    "error in a used constant": (
        "constexpr std::optional<int> held = 3;\n"
        "constexpr int helper() { return held.has_value() ? 3 : 0; }\n" + MACRO, MAIN,
        ["[GTI-S2003]: Cannot initialize 'held' of type 'std::optional<int32_t>' with a "
         "value of type 'int32_t'.", OUTSIDE],
        ["[GTI-S2003]: Cannot initialize 'held' of type 'std::optional<int32_t>' with a "
         "value of type 'int32_t'."]),
}


def build(gti, directory, engine, **settings):
    run = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull, "--color=never"],
                         cwd=directory, capture_output=True, text=True, timeout=300,
                         env=dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_CACHE="1",
                                  **settings))
    return run.returncode, re.findall(r": error(\[.*)", run.stderr), run.stderr


def main():
    gti, failed = os.path.abspath(sys.argv[1]), False
    for number, (name, case) in enumerate(CASES.items()):
        library, caller, interpreted, *native = case
        directory = Path(f"case{number}")
        directory.mkdir(exist_ok=True)
        (directory / "library.gti").write_text(HEAD + library)
        (directory / "main.gti").write_text(caller)
        for engine, expected in (("interpreter", interpreted),
                                 ("aot", native[0] if native else interpreted)):
            code, errors, _ = build(gti, directory, engine)
            if errors != expected or (code == 0) != (not expected):
                failed = True
                print(f"{name}, {engine}: exit {code}\n  expected {expected}\n  got      {errors}")
    # A refusal comes before any resident work (RFC 0020 Phase 5, R5-4): with
    # resident libraries on or compared, no worker starts and nothing loads.
    for resident in ("on", "compare"):
        code, errors, log = build(gti, Path("case0"), "aot", GTI_MACRO_RESIDENT=resident,
                                  GTI_TRACE_MACRO_UNITS="1")
        started = re.findall(r"^macro-(?:resident|worker) .*$", log, re.M)
        if errors != [REFUSAL] or code == 0 or started:
            failed = True
            print(f"refusal, resident {resident}: exit {code}, {errors}, {started}")
    sys.exit(failed)


main()
