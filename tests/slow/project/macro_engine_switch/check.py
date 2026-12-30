"""Build one project with both macro engines in turn.

usage: check.py GTI switched|refused|detached|failed|limits|nested
       check.py GTI records interpreter|aot

What a build reuses is a subject here. With GTI_NATIVE_BORROW_CHECK=1 a build
reuses no proof, program or expansion of an earlier one, so each case then
states that every macro runs again, with the same results.
"""
from hashlib import sha256
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import signal
import subprocess
import sys

gti = os.path.abspath(sys.argv[1])
ENGINES = ("interpreter", "aot")
ENFORCING = os.environ.get("GTI_NATIVE_BORROW_CHECK") == "1"
namespace = secrets.token_hex(32)
stores = [Path(pwd.getpwuid(os.geteuid()).pw_dir) / f".gti-macro-{kind}-v1" / namespace
          for kind in ("producers", "libraries", "expansions")]
work = Path("work").resolve()

# The expansion is "mark-one". No source holds that text, so where it is found
# in a compiled package it is a result of the macro.
MACRO = """import std.string;
import std.string_view;
import std.syntax;
export #macro(proc) std::syntax::expr NAME(std::syntax::tokens input) {
  mut std::string text = std::string("\\"mark-");
  text.append("one\\"");
  return std::syntax::parse(std::syntax::literal(text.view(), std::syntax::location(input, 0u64, 1u64)));
}
"""
# Native code has no form for this comma, on a branch that never runs, and
# refuses the macro. See procedural_refusal_reported, whose REFUSED this is.
HELPER = ("constexpr int helper() { mut int k = 0; if (k == 5) { "
          "std::string_view b = (k = 1, \"abc\"); return int(b.size()); } return 3; }\n")
REFUSAL = "The native macro engine does not support procedural macro '%s': procedural host: unsupported text producer"
FILES = {
    "words/gti.toml": """manifest-version = 1
[package]
name = "words"
version = "1.0.0"
[modules]
words = "src/lib.gti"
macros = "src/macros.gti"
[targets.words]
kind = "gti-library"
root = "src/lib.gti"
library-profile = "package"
""",
    "words/src/macros.gti": "export module macros;\n" + MACRO.replace("NAME", "word"),
    "words/src/lib.gti": "export module words;\nimport macros;\nimport std.string_view;\n"
    # 111, the "o" of "one", from the package's own object if that is linked.
    "export namespace words { int marked(int n) { return n + int(uint8_t(word!({0})[5])); } }\n",
    "app/gti.toml": """manifest-version = 1
[package]
name = "app"
version = "1.0.0"
[package.build-script]
source = "build.gti"
[dependencies]
words = { path = "../words" }
[targets.app]
kind = "executable"
root = "src/main.gti"
""",
    "app/script.gti": "export module script;\n" + MACRO.replace("NAME", "scripted"),
    "app/build.gti": 'import "script.gti";\nint main() { return scripted!({0}) == "mark-one" ? 0 : 3; }\n',
    "app/src/local.gti": "export module local;\n" + MACRO.replace("NAME", "local"),
    # This one reads a file of its caller, so its result is kept apart.
    "app/src/file.gti": "export module file;\nimport std.macro;\n" + MACRO.replace("NAME", "observed").replace(
        "  mut std::string text", '  if (!std::macro::caller().read("theme.txt")) return std::syntax::parse(input);\n'
        "  mut std::string text"),
    "app/theme.txt": "dark\n",
    "app/src/main.gti": 'import words;\nimport words.macros;\nimport "local.gti";\nimport "file.gti";\nimport std.io;\nint main() {\n'
    "  std::println(words::marked(1));\n  std::println(word!({1}));\n  std::println(local!({2}));\n  std::println(observed!({3}));\n  return 0;\n}\n",
}


def write():
    shutil.rmtree(work, ignore_errors=True)
    for path, text in FILES.items():
        (work / path).parent.mkdir(parents=True, exist_ok=True)
        (work / path).write_text(text)


def run(engine, directory, *command, kill=False, **settings):
    """The exit status, the name of every invocation that ran, and the output.
    With kill, this compiler's own worker is stopped at its first request."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_MACRO")}
    env.update(GTI_MACRO_ENGINE=engine, GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_TRACE_MACRO_UNITS="1", **settings)
    with subprocess.Popen([gti, *command, "--offline", "--color=never"], cwd=work / directory, env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as process:
        log = ""
        for line in process.stdout:
            log += line
            worker = kill and re.match(r"macro-worker request=\d+ pid=(\d+) parent=(\d+) ", line)
            if worker and int(worker[2]) == process.pid:
                os.kill(int(worker[1]), signal.SIGKILL)
        status = process.wait(timeout=120)
    # A switch is an ordinary rebuild. It never reads as a damaged package.
    assert not re.search(r"incompatible|corrupt", log), log
    ran = re.findall(r"^macro-request request=\d+ producer=\w+ name=(\w+) engine=(\w+) ", log, re.M)
    assert all(by == engine for _, by in ran), (engine, ran, log)
    return status, sorted(name for name, _ in ran), log


# The invocations of a first build: one of `word` is in the package.
ALL = ["local", "observed", "scripted", "word", "word"]


def edit_caller():
    main = work / "app/src/main.gti"
    text = main.read_text()
    main.write_text(text.replace("int main() {\n", "int main() {\n  // edited\n  int kept%d = 1;\n" % len(text)))


def printed(log):
    return log.count("mark-one\n") == 3 and "112\n" in log


def artifact(package):
    path, = (work / package / "build/gti").rglob("words.gtilib")
    return path


def switched():
    """Each switch, there and back, runs the selected engine for every macro."""
    write()
    for number, engine in enumerate((*ENGINES, *ENGINES)):
        status, ran, log = run(engine, "app", "run", "-v")
        assert status == 0 and printed(log), log
        # The first build of each engine runs them all: once in the package,
        # the others in the build script and the program. Back again, the
        # engine's own finished program is there; its package file is not.
        if ENFORCING:
            assert set(ran) == set(ALL) or number >= 2 and set(ran) <= {"word"}, (engine, ran, log)
        else:
            assert ran == (ALL if number < 2 else ["word"]), (engine, ran, log)
        # The first build learns which files the macros read. Once the next one
        # has saved its work with them, the same engine finds the finished build.
        run(engine, "app", "run", "-v")
        status, ran, log = run(engine, "app", "run", "-v")
        assert status == 0 and not ran and printed(log), (engine, ran, log)
    # After an edit of the calling function a build reuses what its own engine
    # kept of the package's macro, in the package table or the project's.
    for engine in (*ENGINES, *ENGINES):
        for step in range(2):
            edit_caller()
            status, ran, log = run(engine, "app", "run", "-v")
            assert status == 0 and printed(log), log
            if ENFORCING:
                assert {"word", "local"} <= set(ran) and "dependency macro expansion" not in log, (engine, step, ran, log)
            else:
                assert not step or "word" not in ran and "dependency macro expansion" in log, (engine, step, ran, log)
    status, ran, log = run(engine, "app", "run", "-v", GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_DISABLE_CACHE="1")
    assert status == 0 and printed(log), log


# What a build leaves for later ones that can hold or lead to a macro's result.
CACHE = "app/build/gti/cache/"
RECORDS = [CACHE + kind for kind in (
    "verified-units-v1", "verified-expansions-v1", "staged-macros-v1", "frontend-v3", "parsed-bodies-v1",
    "records-v1", "checked-v1", "macro-inputs-v2", "codegen-unit-v1")] + ["app/build/gti/packages"]
# Without these, the tables of expansions and macro programs are asked first.
AHEAD = (CACHE + "records-v1", CACHE + "checked-v1", CACHE + "codegen-unit-v1", "app/build/gti/packages",
         "app/build/gti/dev")


def records():
    """With all of one engine's records there, the other engine runs every macro."""
    kept = Path("kept").resolve()
    for maker in sys.argv[3:]:
        write()
        toolchain(run(maker, "app", "check", "-v", "--progress=plain")[2])
        for _ in range(2):  # Some records wait for the files the first one read.
            status, ran, log = run(maker, "app", "run", "-v")
            assert status == 0 and printed(log), log
        shutil.rmtree(kept, ignore_errors=True)
        shutil.copytree(work, kept, symlinks=True)
        for place in RECORDS:
            assert (kept / place).exists(), place
        # One engine's package file names its expansions as its own.
        rows = [path.read_bytes().count(b"package-expansions-v2:" + engine.encode())
                for path in (kept / "app/build/gti/packages").rglob("*.gtilib") for engine in ENGINES]
        assert sum(rows) == rows[ENGINES.index(maker)] == 1, (maker, rows)
        for missing in ((), AHEAD):
            for user in ENGINES:
                shutil.rmtree(work)
                shutil.copytree(kept, work, symlinks=True)
                for place in missing:
                    shutil.rmtree(work / place)
                edit_caller()
                # The home stores, which only the native engine has, stay out.
                status, ran, log = run(user, "app", "run", "-v", GTI_MACRO_DISABLE_CACHE="1")
                assert status == 0 and printed(log), log
                # The same records answer for the engine that made them, and
                # what they answer starts no worker.
                assert user == maker and len(ran) < 5 or ran == ALL and user != maker, (maker, missing, user, ran, log)
                started = len(re.findall(r"^macro-native request=", log, re.M))
                assert started == (len(ran) if user == "aot" else 0), (maker, missing, user, ran, log)


def toolchain(log):
    """The precompiled standard library serves both engines, because no
    procedural macro has a result in it: its sources call none, and its
    packages name no expansions."""
    sources = Path(re.search(r"Parsing +(\S+)/prelude\.gti", log)[1])
    texts = [path.read_text() for path in sources.rglob("*.gti")]
    macros = {name for text in texts for name in re.findall(r"#macro\(proc\)[^(;]*?(\w+)(?:<[^(]*>)?\(", text)}
    assert "concat" in macros, (sources, macros)
    called = [name for text in texts for name in macros if re.search(rf"\b{name}!\s*[({{]", text)]
    assert not called, called
    for package in (Path(gti).parent / "precompiled-stdlib").rglob("*.gtilib"):
        assert b"package-expansions" not in package.read_bytes(), package


def refused():
    """An interpreter build does not hide a macro that native code refuses."""
    for place, name in (("words/src/macros.gti", "word"), ("app/src/local.gti", "local"), ("app/script.gti", "scripted")):
        write()
        path = work / place
        text = path.read_text().replace("export #macro", HELPER + "export #macro")
        path.write_text(text.replace("  mut std::string text", "  if (helper() == 4) return std::syntax::parse(input);\n"
                                     "  mut std::string text"))
        status, ran, log = run("interpreter", "app", "run", "-v")
        assert status == 0 and name in ran, log
        for again in range(2):  # Nor is the refusal itself saved as a result.
            status, ran, log = run("aot", "app", "run", "-v")
            assert status and REFUSAL % name in log, log
        status, ran, log = run("interpreter", "app", "run", "-v")
        assert status == 0 and printed(log), log


def detached():
    """A package given as a file supplies its sources. The engine selected here
    expands them, whichever engine made the file and wherever that was."""
    for maker in ENGINES:
        write()
        status, ran, log = run(maker, "words", "build", "words")
        assert status == 0 and ran, log
        made = artifact("words").read_bytes()
        assert bool(made.count(b"mark-one")) != ENFORCING
        manifest = FILES["app/gti.toml"].replace('words = { path = "../words" }', "").replace("[dependencies]\n", "")
        (work / "app/gti.toml").write_text(manifest + """[targets.app.compiled-library]
package = "words"
target = "words"
path = "words.gtilib"
interface = "words.gti"
""")
        shutil.rmtree(work / "words")
        # The file made here has this machine's receipt. The other one is as
        # from elsewhere, and every result of its macros says "mark-TWO".
        payload = made[:-64].replace(b"mark-one", b"mark-TWO")
        foreign = payload + sha256(payload).hexdigest().encode()
        for bytes_, receipt in ((made, True), (foreign, False)):
            for user in ENGINES:
                shutil.rmtree(work / "app/build", ignore_errors=True)
                (work / "app/words.gtilib").write_bytes(bytes_)
                status, ran, log = run(user, "app", "run", "-v", GTI_MACRO_DISABLE_REPLAY="1")
                linked = "reused compiled package code at" in log
                assert status == 0 and "mark-TWO" not in log and printed(log), (maker, user, log)
                assert linked == (receipt and maker == user) or ENFORCING and not linked, (maker, user, receipt, log)
                assert linked or ran.count("word") >= 2, (maker, user, receipt, ran, log)


def alone(calls):
    """A program without packages that calls `local` and `same` as given."""
    shutil.rmtree(work, ignore_errors=True)
    (work / "app/src").mkdir(parents=True)
    (work / "app/gti.toml").write_text('manifest-version = 1\n[package]\nname = "app"\nversion = "1.0.0"\n'
                                       '[targets.app]\nkind = "executable"\nroot = "src/main.gti"\n')
    (work / "app/src/local.gti").write_text(FILES["app/src/local.gti"] + """
export #macro(proc) std::syntax::expr same(std::syntax::tokens input) {
  return std::syntax::parse(std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64));
}
""")
    (work / "app/src/main.gti").write_text('import "local.gti";\nint main() {\n  return %s;\n}\n' % calls)


def errors(log):
    return re.findall(r"error(\[.*)", log)


def failed():
    """A lost worker and a used-up limit are reported by every build that meets
    them. None is kept as the invocation's result."""
    # Under validation a lost worker is not replaced. This macro asks for a file,
    # and the compiler holds that answer back until long after the worker is stopped.
    alone("0")
    for name in ("app/src/file.gti", "app/theme.txt"):
        (work / name).write_text(FILES[name])
    (work / "app/src/main.gti").write_text(
        'import "file.gti";\nint main() { return observed!({1}) == "mark-one" ? 0 : 3; }\n')
    lost = dict(kill=True, GTI_COMPILER_VALIDATION="1", GTI_TEST_PROCEDURAL_QUERY_DELAY_MS="5000")
    for again in range(2):
        status, ran, log = run("aot", "app", "run", "-v", **lost)
        assert status and ran == ["observed"], (ran, log)
        assert "could not run procedural macro 'observed'" in log and "SIGKILL" in log, log
    status, ran, log = run("aot", "app", "run", "-v")
    assert status == 0 and ran == ["observed"] and "macro-native " in log, log
    call = "local!({1}) == \"mark-one\" ? 0 : 3"
    # The home store keeps a used-up limit under the exact limit and answers
    # with it (macro_native_replay). The project's records never do.
    for engine, stored in (("aot", {}), ("aot", {"GTI_MACRO_DISABLE_CACHE": "1"}), ("interpreter", {})):
        alone(call)
        for again in range(2):
            status, ran, log = run(engine, "app", "run", "-v", "--constexpr-steps", "200", **stored)
            assert status and ran == ["local"], (engine, ran, log)
            assert len(errors(log)) == 1 and "limit" in errors(log)[0], log
            assert not re.search(r"^macro-replay$", log, re.M), log
            assert engine != "aot" or not stored or log.count("macro-native ") == 1, log
        status, ran, log = run(engine, "app", "run", "-v", **stored)
        assert status == 0 and ran == ["local"], log


def limits():
    """A replayed expansion charges what running it charged. At the lowest limit
    that a run fits, and one step to either side, replay and execution agree:
    inside a program, and from an earlier build's records."""
    call = "local!({1}).size() == 8u64 ? 0 : 3"
    executing = {"GTI_MACRO_DISABLE_REPLAY": "1"}

    def build(engine, limit, calls, **settings):
        # The home stores, which would answer an execution, stay out.
        status, ran, log = run(engine, "app", "run", "-v", "--constexpr-steps", str(limit),
                               GTI_MACRO_DISABLE_CACHE="1", **settings)
        replays = len(re.findall(r"^macro-replay$", log, re.M))
        assert len(ran) + replays == calls, (engine, limit, ran, log)
        assert not status or len(errors(log)) == calls and "limit" in errors(log)[0], log
        return status, errors(log), replays

    alone(call)
    steps = int(re.search(r"^macro-execution engine=aot steps=(\d+) failure=0 ",
                          run("aot", "app", "run", "-v", GTI_MACRO_DISABLE_CACHE="1")[2], re.M)[1])
    # Preparing the call takes a few steps more than the macro itself.
    low, high = steps - 1, steps + 128
    while high - low > 1:
        middle = (low + high) // 2
        alone(call)
        low, high = (middle, high) if build("aot", middle, 1, **executing)[0] else (low, middle)
    for limit in (high - 1, high, high + 1):
        alone("(%s) + (%s)" % (call, call))
        executed = build("aot", limit, 2, **executing)
        assert (executed[0] == 0) == (limit >= high) and not executed[2], (limit, executed)
        alone("(%s) + (%s)" % (call, call))
        assert build("interpreter", limit, 2, **executing) == executed, (limit, executed)
        alone("(%s) + (%s)" % (call, call))
        replayed = build("aot", limit, 2)
        assert replayed[:2] == executed[:2] and replayed[2] == (limit >= high), (limit, replayed, executed)
        # The next build finds the call in this one's records, or in none that
        # the lifetime check may use. Then only its second call is replayed.
        main = work / "app/src/main.gti"
        main.write_text(main.read_text().replace("int main() {\n", "int main() {\n  int edited = 1;\n"))
        replayed = build("aot", limit, 2)
        found = 1 if ENFORCING else 2
        assert replayed[:2] == executed[:2] and replayed[2] == found * (limit >= high), (limit, replayed, executed)

# The expansion holds its argument twice, so both inner invocations are the
# same tokens and the second repeats the first.
PAIR = """
export #macro(proc) std::syntax::expr pair(std::syntax::tokens input) {
  auto inner = std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64);
  mut auto output = std::syntax::join(inner, std::syntax::punctuation("+", std::syntax::location(input, 0u64, 1u64)));
  output = std::syntax::join(output, inner);
  return std::syntax::parse(output);
}
"""


def nested():
    """Inner invocations share the outer one's step budget. A repeated one
    charges what running it would, and no earlier build or package answers one."""
    call = "pair!({local!({1}).size()}) == 16u64 ? 0 : 3"

    def order(log):
        """What ran by name, and "replay", in the order of the trace."""
        return [name or "replay" for name in re.findall(r"^macro-(?:request .* name=(\w+) |replay$)", log, re.M)]

    def build(limit, *flags, **settings):
        # The home stores, which would answer an execution, stay out.
        return run("aot", "app", "run", "-v", "--constexpr-steps", str(limit), *flags,
                   GTI_MACRO_DISABLE_CACHE="1", **settings)

    def fresh():
        alone(call)
        path = work / "app/src/local.gti"
        path.write_text(path.read_text() + PAIR)

    # The lowest limit at which the call fits when everything runs.
    executing = {"GTI_MACRO_DISABLE_REPLAY": "1"}
    fresh()
    steps = [int(n) for n in re.findall(r"^macro-execution engine=aot steps=(\d+) failure=0 ",
                                        build(1 << 20, **executing)[2], re.M)]
    assert len(steps) == 3, steps
    # Preparing the three calls takes a few steps more than the macros.
    low, high = sum(steps) - 1, sum(steps) + 512
    while high - low > 1:
        middle = (low + high) // 2
        fresh()
        low, high = (middle, high) if build(middle, **executing)[0] else (low, middle)
    # It is the lowest with replay too. A repeated call that charged less than
    # its run would fit one step below, one that charged more would not fit.
    for settings, ran in ((executing, ["pair", "local", "local"]), ({}, ["pair", "local", "replay"])):
        for limit in (high - 1, high):
            fresh()
            status, _, log = build(limit, **settings)
            assert (status == 0) == (limit == high) and (not status or "limit" in errors(log)[0]), (limit, high, log)
            assert order(log) == ran, (limit, order(log), log)

    # The next build finds the outer invocation in the records, not the inner.
    fresh()
    assert build(1 << 20)[0] == 0
    main = work / "app/src/main.gti"
    main.write_text(main.read_text().replace("int main() {\n", "int main() {\n  int edited = 1;\n"))
    status, _, log = build(1 << 20)
    assert status == 0 and order(log) == ["pair" if ENFORCING else "replay", "local", "replay"], (order(log), log)
    assert ("reused 1 dependency macro expansion" in log) != ENFORCING, log

    # So does a program that checks a package's generic body for itself. The
    # second build has only the package file left to look in.
    write()
    (work / "app/gti.toml").write_text(FILES["app/gti.toml"].replace(
        '[package.build-script]\nsource = "build.gti"\n', ""))
    macros, library = work / "words/src/macros.gti", work / "words/src/lib.gti"
    macros.write_text(macros.read_text() + PAIR)
    library.write_text("export module words;\nimport macros;\nimport std.string_view;\nexport namespace words {\n"
                       "int kept<T>(T n) { return int(sizeof(T)) + int(pair!({word!({0}).size()})); }\n}\n")
    (work / "app/src/main.gti").write_text("import words;\nint main() { return words::kept<int>(1) - 20; }\n")
    assert build(1 << 20)[0] == 0
    for place in ("app/build/gti/cache", "app/build/gti/dev"):
        shutil.rmtree(work / place)
    status, _, log = build(1 << 20)
    assert status == 0, log
    if ENFORCING:
        assert order(log)[:3] == ["pair", "word", "replay"], (order(log), log)
    else:
        assert order(log)[:3] == ["replay", "word", "replay"] and "pair" not in order(log), (order(log), log)
    assert bool(re.search(r"reused \d+ dependency macro expansion", log)) != ENFORCING, log


try:
    {"switched": switched, "records": records, "refused": refused, "detached": detached,
     "failed": failed, "limits": limits, "nested": nested}[sys.argv[2]]()
finally:
    for store in stores:
        shutil.rmtree(store, ignore_errors=True)
