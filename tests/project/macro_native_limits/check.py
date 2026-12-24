"""Large types in a macro's helper, native against the interpreter.

usage: check.py GTI quick|equal|limits|large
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
OBJECT = 8 << 20


def library(size, body, result, calls=0):
    """A payload enum whose small variant is the one used, so that values of
    any size cost the interpreter a few steps."""
    return f"""export module library;
import std.syntax;
import std.memory;
import std.utility;
import std.string;
import std.string_view;
import std.vector;
enum class Tok {{ End, Big(int[{size}] a), Num(int n) }};
class Holder {{ public: mut Tok t; constexpr Holder(Tok a) : t(std::move(a)) {{}} }};
class Table {{ public: mut Tok[3] t; constexpr Table() : t({{Tok::Num(1), Tok::Num(1), Tok::Num(1)}}) {{}} }};
constexpr int tag(Tok& t) {{ switch (t) {{ case Tok::End: return 1; case Tok::Big: return 2; case Tok::Num(n): return n; }} }}
constexpr int deep(int d) {{ mut Tok t = Tok::Num(1); if (d == 0) return tag(t); return deep(d - 1) + tag(t); }}
constexpr int plain(int d) {{ if (d == 0) return 1; return plain(d - 1) + 1; }}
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
    "plain": "total = plain(%d - 1);",
    # A 16 KB string changed and viewed again in each round.
    "views": """mut std::string s = std::string("abcdefgh");
  for (mut int i = 0; i < 11; i++) { std::string t = std::string(s.view()); s.append(t.view()); }
  for (mut int i = 0; i < %d; i++) {
    mut uint64_t k = uint64_t(i %% 16000); s[k] = 'A'; if (s.view().size() == 16384u64) { total = total + 1; } s[k] = 'b';
  }""",
}


def frames(name, size, locals_, calls):
    """A recursion of `calls` calls, each with `locals_` values of its own."""
    where = program(name, size, "deep", calls)
    text = (where / "library.gti").read_text()
    old = "{ mut Tok t = Tok::Num(1); if (d == 0) return tag(t); return deep(d - 1) + tag(t); }"
    values = " ".join(f"mut Tok t{i} = Tok::Num(1);" for i in range(locals_))
    total = " + ".join(f"tag(t{i})" for i in range(locals_))
    assert text.count(old) == 1 and text.count(f"helper() == {calls} ") == 1
    text = text.replace(old, f"{{ {values} if (d == 0) return {total}; return deep(d - 1) + {total}; }}")
    (where / "library.gti").write_text(text.replace(f"helper() == {calls} ", f"helper() == {calls * locals_} "))
    return where


def program(name, size, place, count, calls=0):
    where = Path("work", name)
    where.mkdir(parents=True, exist_ok=True)
    text = PLACES[place]
    (where / "library.gti").write_text(library(size, text % ((count,) * text.replace("%%", "").count("%d")), count, calls))
    (where / "main.gti").write_text('import "library.gti";\nint main() { return choose!({42}); }\n')
    return where


def run(where, engine, steps=None, options=(), save=None, whole=False, **settings):
    environment = {key: value for key, value in os.environ.items() if not key.startswith("GTI_MACRO")}
    environment.update(GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1",
                       GTI_MACRO_CACHE_NAMESPACE=secrets.token_hex(32), GTI_MACRO_DISABLE_CACHE="1", **settings)
    if save:
        environment["GTI_MACRO_CACHE_NAMESPACE"] = save
        del environment["GTI_MACRO_DISABLE_CACHE"], environment["GTI_MACRO_DISABLE_REPLAY"]
    limit = [f"--constexpr-steps={steps}"] if steps else list(options)
    done = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull, *limit], cwd=where, env=environment,
                          capture_output=True, text=True, timeout=300)
    outcome = re.findall(rf"^macro-(?:execution|host-unavailable) engine={engine} (.*)$", done.stderr, re.M)
    assert outcome, done.stderr
    if whole:
        return done.stderr
    errors = [line for line in done.stderr.splitlines() if re.search(r"error|note:|hint|SIG|retried", line)]
    return done.returncode, outcome, errors


def quick():
    """One program for each way a large object used to end a request, and the
    two limits a large object meets."""
    for place, size, count in (("owner", 8400, 1000), ("vector", 8400, 1000), ("deep", 20000, 200)):
        where = program("quick", size, place, count)
        expected, actual = run(where, "interpreter"), run(where, "aot")
        assert expected[0] == 0 and actual == expected, (place, expected, actual)
    for size, count, text in ((OBJECT // 4 - 1, 1, VALUE), (OBJECT // 4 - 2, 128, STOPPED + STACK)):
        code, _, errors = run(program("quick", size, "deep", count), "aot")
        assert code == 65 and re.search(text, "\n".join(errors), re.M), (size, count, code, errors)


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

    for place in ("local", "owner", "vector", "field", "array", "deep", "mutual"):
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


MODES = ("on", "off", "compare")
UNSUPPORTED = "does not support procedural macro 'choose': "
VALUE = UNSUPPORTED + rf"'\w+' uses a value of (\d+) bytes; the native engine allows less than {OBJECT}$"
STOPPED = "could not run procedural macro 'choose': "
STACK = rf"its nested calls need (\d+) bytes of stack; the native engine allows at most {1 << 30}$"
MEMORY = rf"its live objects and pointers need (\d+) bytes; the native engine allows at most {1 << 30}$"
CALLS = rf"its calls of std.syntax, std.macro and text services number (\d+); the native engine allows at most {1 << 18}$"
SENT = r"its calls of std.syntax, std.macro and text services take this many bytes to send: (\d+); the native engine allows at most 32505856$"


def fits(where, *options):
    """The last program before a limit: as the interpreter in every mode."""
    expected = run(where, "interpreter", options=options)
    assert expected[0] == 0, expected
    for mode in MODES:
        actual = run(where, "aot", options=options, GTI_MACRO_RESIDENT=mode)
        assert actual == expected, (where, mode, expected, actual)


def passes(where, text, value, *options):
    """The first program past a limit. The interpreter completes. Native says
    the same in every mode, with the value that passed the limit, and two
    builds that may save keep nothing and both say it."""
    assert run(where, "interpreter", options=options)[0] == 0, where
    seen = [run(where, "aot", options=options, GTI_MACRO_RESIDENT=mode) for mode in MODES]
    namespace = secrets.token_hex(32)
    home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
    stores = [home / f".gti-macro-{kind}-v1" / namespace for kind in ("producers", "libraries", "expansions")]
    try:
        seen += [run(where, "aot", options=options, save=namespace) for _ in range(2)]
        kept = [file for store in stores[1:] for file in store.rglob("*")
                if file.is_file() and not file.name.startswith(".")]
        assert not kept, kept
    finally:
        for store in stores:
            shutil.rmtree(store, ignore_errors=True)
    code, _, errors = seen[0]
    report = "\n".join(errors)
    found = re.search(text, report, re.M)
    assert code == 65 and found and int(found[1]) == value, (where, code, report)
    assert "SIG" not in report and "retried" not in report, report
    assert "GTI_MACRO_ENGINE=interpreter" in run(where, "aot", options=options, whole=True), where
    assert all(other == seen[0] for other in seen), (where, seen)


def limits():
    # One value: a payload enum's tag and its largest variant.
    for place in ("local", "owner", "vector", "field"):
        fits(program("value", OBJECT // 4 - 2, place, 1))
        passes(program("value", OBJECT // 4 - 1, place, 1), VALUE, OBJECT)
    # The stack, with the largest frame there is, up to the last call that
    # fits; then with the smallest, to the deepest call depth a compiler takes.
    where = program("stack", OBJECT // 4 - 2, "deep", 127)
    fits(where)
    where = program("stack", OBJECT // 4 - 2, "deep", 128)
    needed = int(re.search(STACK, "\n".join(run(where, "aot")[2]), re.M)[1])
    assert 1 << 30 < needed < (1 << 30) + (1 << 20), needed
    passes(where, STOPPED + STACK, needed)
    fits(program("plain", 8, "plain", 16000), "--constexpr-depth=16384")
    # Frames far above what the stack holds beside the limit (64 MiB): 40 values
    # of just under 8 MiB in each call, the last call that fits and the first
    # that does not; then one frame above the whole limit.
    fits(frames("wide", OBJECT // 4 - 2, 40, 3))
    for where in (frames("wide", OBJECT // 4 - 2, 40, 4), frames("single", OBJECT // 4 - 2, 160, 1)):
        needed = int(re.search(STACK, "\n".join(run(where, "aot")[2]), re.M)[1])
        assert needed > (1 << 30) + (80 << 20), needed
        passes(where, STOPPED + STACK, needed)
    # The call depth wins where one call passes both limits. The fourth `deep`
    # is the sixth call, after the macro and its helper: a limit of 5 stops it
    # and so does its frame. With 6 the frame comes first, for the interpreter
    # goes on to the calls below.
    where = frames("both", OBJECT // 4 - 2, 40, 4)
    for depth in range(3, 9):
        options = [f"--constexpr-depth={depth}"]
        expected, actual = run(where, "interpreter", options=options), run(where, "aot", options=options)
        if depth <= 5:
            assert expected[0] == 65 and actual == expected and "call depth" in "\n".join(actual[2]), (
                depth, expected, actual)
        else:
            assert re.search(STOPPED + STACK, "\n".join(actual[2]), re.M), (depth, actual)
    # Calls of the services: these, and the two that make the result.
    fits(program("calls", 8, "local", 1, (1 << 18) - 2))
    passes(program("calls", 8, "local", 1, (1 << 18) - 1), STOPPED + CALLS, (1 << 18) + 1)
    # The interpreter stops first where each round makes a syntax value.
    where = program("nodes", 8, "local", 1)
    text = (where / "library.gti").read_text()
    changed = text.replace("i < 0;", "i < 300000;").replace(
        "if (std::syntax::size(input) == 3u64) {", "if (std::syntax::size(std::syntax::slice(input, 1u64, 2u64)) == 1u64) {")
    assert changed != text
    (where / "library.gti").write_text(changed)
    expected = run(where, "interpreter")
    assert "syntax-tokens limit exceeded" in "\n".join(expected[2]) and expected == run(where, "aot"), expected


def large():
    # 1,000,008 bytes for each element, all alive.
    fits(program("live", 250000, "vector", 1073))
    passes(program("live", 250000, "vector", 1074), STOPPED + MEMORY, 1074 * 1000008)
    # Text built in 16 KB pieces, past the default step budget.
    steps = "--constexpr-steps=80000000"
    where = program("sent", 8, "views", 1950)
    fits(where, steps)
    where = program("sent", 8, "views", 2100)
    needed = int(re.search(SENT, "\n".join(run(where, "aot", options=[steps])[2]), re.M)[1])
    assert 32505856 < needed <= 32505856 + 16384 + 64, needed
    passes(where, STOPPED + SENT, needed, steps)


Path("work").mkdir(exist_ok=True)
{"quick": quick, "equal": equal, "limits": limits, "large": large}[sys.argv[2]]()
