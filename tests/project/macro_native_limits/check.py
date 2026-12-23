"""Large types in a macro's helper, native against the interpreter.

usage: check.py GTI equal|limits
"""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

gti = os.path.abspath(sys.argv[1])
OBJECT, STACK = 8 << 20, 1 << 30


def library(size, body, result, calls=0):
    """A payload enum whose small variant is the one used, so that values of
    any size cost the interpreter a few steps."""
    return f"""export module library;
import std.syntax;
import std.memory;
import std.utility;
import std.vector;
enum class Tok {{ End, Big(int[{size}] a), Num(int n) }};
class Holder {{ public: mut Tok t; constexpr Holder(Tok a) : t(std::move(a)) {{}} }};
class Table {{ public: mut Tok[3] t; constexpr Table() : t({{Tok::Num(1), Tok::Num(1), Tok::Num(1)}}) {{}} }};
constexpr int tag(Tok& t) {{ switch (t) {{ case Tok::End: return 1; case Tok::Big: return 2; case Tok::Num(n): return n; }} }}
constexpr int deep(int d) {{ mut Tok t = Tok::Num(1); if (d == 0) return tag(t); return deep(d - 1) + tag(t); }}
constexpr int even(int d);
constexpr int odd(int d) {{ mut Tok t = Tok::Num(1); if (d == 0) return tag(t); return even(d - 1) + tag(t); }}
constexpr int even(int d) {{ if (d == 0) return 1; return odd(d - 1) + 1; }}
constexpr int calls(std::syntax::tokens input) {{
  mut int n = 0;
  for (mut int i = 0; i < {calls}; i++) {{ if (std::syntax::size(input) == 3u64) {{ n = n + 1; }} }}
  return n;
}}
constexpr int helper() {{
  mut int total = 0;
  {body}
  return total;
}}
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {{
  if (helper() == {result} && calls(input) == {calls}) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong");
}}
"""


PLACES = {
    "local": "for (mut int i = 0; i < %d; i++) { mut Tok t = Tok::Num(1); total = total + tag(t); }",
    "owner": "for (mut int i = 0; i < %d; i++) { std::unique_ptr<Holder> p = std::make_unique<Holder>(Tok::Num(1)); total = total + tag(p->t); }",
    "vector": "mut std::vector<Tok> v{}; for (mut int i = 0; i < %d; i++) { v.push_back(Tok::Num(1)); } for (mut int i = 0; i < %d; i++) { total = total + tag(v[uint64_t(i)]); }",
    "field": "for (mut int i = 0; i < %d; i++) { mut Holder h = Holder(Tok::Num(1)); h.t = Tok::Num(1); total = total + tag(h.t); }",
    "array": "for (mut int i = 0; i < %d; i++) { mut Table h = Table(); total = total + tag(h.t[i %% 3]); }",
    "deep": "total = deep(%d - 1);",
    "mutual": "total = even(%d - 1);",
}


def program(name, size, place, count, calls=0):
    where = Path("work", name)
    where.mkdir(parents=True, exist_ok=True)
    text = PLACES[place]
    (where / "library.gti").write_text(library(size, text % ((count,) * text.replace("%%", "").count("%d")), count, calls))
    (where / "main.gti").write_text('import "library.gti";\nint main() { return choose!({42}); }\n')
    return where


def run(where, engine, steps=None, save=None, **settings):
    environment = {key: value for key, value in os.environ.items() if not key.startswith("GTI_MACRO")}
    environment.update(GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1",
                       GTI_MACRO_CACHE_NAMESPACE=secrets.token_hex(32), GTI_MACRO_DISABLE_CACHE="1", **settings)
    if save:
        environment["GTI_MACRO_CACHE_NAMESPACE"] = save
        del environment["GTI_MACRO_DISABLE_CACHE"], environment["GTI_MACRO_DISABLE_REPLAY"]
    limit = [f"--constexpr-steps={steps}"] if steps else []
    done = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull, *limit], cwd=where, env=environment,
                          capture_output=True, text=True, timeout=300)
    outcome = re.findall(rf"^macro-(?:execution|host-unavailable) engine={engine} (.*)$", done.stderr, re.M)
    assert outcome, done.stderr
    errors = [line for line in done.stderr.splitlines() if re.search(r"error|note:|hint|SIG|retried", line)]
    return done.returncode, outcome, errors


def equal():
    """Sizes, counts and depths under every limit: value, steps, failure kind
    and site, and diagnostics."""
    def same(place, size, count, steps=None, modes=("on",)):
        where = program("equal", size, place, count)
        expected = run(where, "interpreter", steps)
        for mode in modes:
            actual = run(where, "aot", steps, GTI_MACRO_RESIDENT=mode)
            assert actual == expected, (place, size, count, steps, mode, expected, actual)
        return expected

    for place in PLACES:
        for size in (8, 20000):
            _, outcome, _ = same(place, size, 100)
            used = int(re.match(r"steps=(\d+) failure=0 ", outcome[0])[1])
            for steps in (used // 2, used - 7, used) if size > 8 else ():
                same(place, size, 100, steps)
    # 33 MB of owned objects and of elements in all, one alive at a time and
    # together.
    for place in ("owner", "vector"):
        same(place, 8400, 1000, modes=("on", "off", "compare"))
    # Frames of 80 KB: more in all than a thread's usual 8 MiB, up to the call
    # depth limit and past it.
    same("deep", 20000, 200)
    same("mutual", 20000, 400)
    same("deep", 20000, 600)


def limits():
    """The first program past each limit, and the last one before it."""
    def native(name, where, text):
        assert run(where, "interpreter")[0] == 0, name
        seen = [run(where, "aot", GTI_MACRO_RESIDENT=mode) for mode in ("on", "off", "compare")]
        assert seen[0] == seen[1] == seen[2], (name, seen)
        code, _, errors = seen[0]
        report = "\n".join(errors)
        if text is None:
            assert code == 0, (name, report)
        else:
            found = re.search(text, report)
            assert code == 65 and found and "retried" not in report and "SIG" not in report, (name, code, report)
            return found
    # One value: a tag and the array.
    size = OBJECT // 4 - 1
    native("value", program("value", size, "local", 1),
           r"does not support procedural macro 'choose': 'tag' uses a value of 8388608 bytes; "
           r"the native engine allows less than 8388608\b"
           .replace("'tag'", r"'\w+'"))
    # The stack: each call counts a 2.8 MB local. The
    # refusal comes at the first call that does not fit.
    size = 700000
    found = native("stack", program("stack", size, "deep", 500),
                   r"could not run procedural macro 'choose': its nested calls need (\d+) bytes of stack; "
                   r"the native engine allows at most 1073741824\b")
    needed = int(found[1])
    # Two builds that may save: neither keeps the failure, both report it.
    namespace = secrets.token_hex(32)
    home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
    stores = [home / f".gti-macro-{kind}-v1" / namespace for kind in ("producers", "libraries", "expansions")]
    try:
        for _ in range(2):
            again = run(Path("work", "stack"), "aot", save=namespace)
            assert again[0] == 65 and any(found[0] in line for line in again[2]), again
        kept = [file for store in stores[1:] for file in store.rglob("*") if file.is_file() and not file.name.startswith(".")]
        assert not kept, kept
    finally:
        for store in stores:
            shutil.rmtree(store, ignore_errors=True)
    assert STACK < needed < STACK + (size + 5000) * 8, needed
    # Calls of the syntax services. Another call takes the token list apart,
    # one parses the slice.
    CALLS = 1 << 18
    native("calls", program("calls", 8, "local", 1, CALLS - 2), None)
    native("calls", program("calls", 8, "local", 1, CALLS - 1),
           rf"could not run procedural macro 'choose': its calls of std.syntax, std.macro and text services number "
           rf"{CALLS + 1}; the native engine allows at most {CALLS}\b")


Path("work").mkdir(exist_ok=True)
{"equal": equal, "limits": limits}[sys.argv[2]]()
