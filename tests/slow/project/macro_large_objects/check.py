"""Copies, moves and zero fills of large objects in native macros.

usage: check.py GTI

Each program is compiled with a small and a large array. Both engines agree on
the outcome and steps, also with unwritten memory filled with a pattern, and the
saved native libraries have about the same size: the code for one copy does not
grow with the object.
"""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

GTI = os.path.abspath(sys.argv[1])
SCALE = max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
HOME = Path(pwd.getpwuid(os.geteuid()).pw_dir)
LIBRARY = '''export module library;
import std.syntax;
import std.utility;
class Big { public: mut int[COUNT] v = {}; constexpr Big() {} };
constexpr int sum(int[COUNT] x) { return x[0] + x[1] + x[COUNT / 2] + x[COUNT - 1]; }
constexpr int[COUNT] made(int k) { mut int[COUNT] a = {}; a[1] = k; a[COUNT - 1] = 2 * k; return a; }
class Padded { public: mut bool a = true; mut int64_t b = 5i64; mut bool c = true; mut int[COUNT] v = {}; mut bool d = false;
  constexpr Padded() {} };
constexpr int64_t read(Padded& p) { return p.b + int64_t(p.v[1]) + (p.a && p.c && !p.d ? 1i64 : 0i64); }
// The second variant's array starts one int after the first's.
enum class Shift { Low(int[COUNT] a), High(int k, int[COUNT] a) };
constexpr int total(Shift& s) {
  switch (s) { case Shift::Low(a): return sum(a); case Shift::High(k, a): return k + sum(a); }
}
constexpr Big changed(mut Big b) { b.v[COUNT / 2] = 4; return b; }
constexpr int helper() { BODY }
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper() == RESULT) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong");
}
'''
PROGRAMS = {
    "zero": ("mut int[COUNT] a = {}; a[1] = 3; return sum(a);", 3),
    "assigned": ("mut int[COUNT] a = {}; mut int[COUNT] b = {}; a[1] = 3; a[COUNT - 1] = 5; b = a; a[1] = 9; "
                 "return sum(b);", 8),
    "onto itself": ("mut int[COUNT] a = {}; a[1] = 3; a[COUNT - 1] = 5; a = a; return sum(a);", 8),
    "returned": ("auto a = made(7); auto b = made(1); return sum(a) + sum(b);", 24),
    "class copied": ("mut Big a = Big(); a.v[1] = 2; mut Big b = a; a.v[1] = 8; a = b; return sum(a.v) + sum(b.v);", 4),
    "class moved": ("mut Big a = Big(); a.v[1] = 1; mut Big b = changed(std::move(a)); return sum(b.v);", 5),
    "padded": ("mut Padded a = Padded(); a.v[1] = 2; mut Padded b = a; a.v[1] = 7; a = b; "
               "return int(read(a) + read(b));", 16),
    "shifted up": ("mut int[COUNT] x = {}; x[0] = 1; x[1] = 2; x[COUNT / 2] = 3; x[COUNT - 1] = 4; "
                   "mut Shift s = Shift::Low(x); "
                   "switch (s) { case Shift::Low(a): s = Shift::High(5, a); break; case Shift::High(k, a): break; } "
                   "return total(s);", 15),
    "shifted down": ("mut int[COUNT] x = {}; x[0] = 1; x[1] = 2; x[COUNT / 2] = 3; x[COUNT - 1] = 4; "
                     "mut Shift s = Shift::High(5, x); "
                     "switch (s) { case Shift::Low(a): break; case Shift::High(k, a): s = Shift::Low(a); break; } "
                     "return total(s);", 10),
}
SMALL, LARGE = 100, 20000


def run(directory, engine, namespace, **settings):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1",
               GTI_MACRO_CACHE_NAMESPACE=namespace, **settings)
    env.pop("GTI_MACRO_DISABLE_CACHE", None)
    done = subprocess.run([GTI, "main.gti", "--emit-mir", "-o", os.devnull, "--progress=never"], cwd=directory,
                          env=env, text=True, capture_output=True, timeout=60 * SCALE)
    traces = re.findall(rf"^macro-execution engine={engine} (.*)$", done.stderr, re.M)
    assert done.returncode == 0 and len(traces) == 1, (directory, engine, done.stderr[-3000:])
    return traces


sizes = {}
for name, (body, result) in PROGRAMS.items():
    for count in (SMALL, LARGE):
        directory = Path(f"{name.replace(' ', '-')}-{count}")
        directory.mkdir()
        (directory / "library.gti").write_text(
            LIBRARY.replace("BODY", body).replace("RESULT", str(result)).replace("COUNT", str(count)))
        (directory / "main.gti").write_text('import "library.gti";\nint main() { return choose!({42}); }\n')
        namespace = secrets.token_hex(32)
        try:
            traces = [run(directory, engine, namespace) for engine in ("interpreter", "aot")]
            assert traces[0] == traces[1], (name, count, traces)
            # Memory a request did not write holds a pattern under validation, and
            # compare mode wants the same reply from a fresh worker: neither
            # shows if an object's padding reaches a result.
            assert run(directory, "aot", namespace, GTI_COMPILER_VALIDATION="1",
                       GTI_MACRO_RESIDENT="compare") == traces[1], (name, count)
            library, = (HOME / ".gti-macro-libraries-v1" / namespace).glob("[0-9a-f]" * 64)
            sizes[name, count] = library.stat().st_size
        finally:
            for kind in ("producers", "libraries", "expansions"):
                shutil.rmtree(HOME / f".gti-macro-{kind}-v1" / namespace, ignore_errors=True)
# A linked image is a whole number of pages.
for name in PROGRAMS:
    assert abs(sizes[name, LARGE] - sizes[name, SMALL]) <= 2 * 16384, sizes
