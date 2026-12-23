"""Which engine runs a macro, and what a build says when native cannot.

usage: check.py GTI
"""
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys

GTI = os.path.abspath(sys.argv[1])
SCALE = max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
HEAD = "export module library;\nimport std.syntax;\nimport std.string_view;\n"
MACRO = '''export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper() == 3) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong");
}
'''
ACCEPTED = "constexpr int helper() { mut int k = 0; for (mut int i = 0; i < 3; i++) k = k + 1; return k; }\n"
# As in procedural_refusal_reported: native code has no form for this branch,
# which never runs. Once it has one, put another refused program here.
REFUSED = ("constexpr int helper() { mut int k = 0; if (k == 5) { "
           "std::string_view b = (k = 1, \"abc\"); return int(b.size()); } return 3; }\n")
MAIN = 'import "library.gti";\nint main() { return choose!({42}); }\n'
ESCAPE = "Set GTI_MACRO_ENGINE=interpreter to run macros in the interpreter."


def run(arguments, directory, engine=None, **settings):
    env = {k: v for k, v in os.environ.items() if k != "GTI_MACRO_ENGINE" and not k.startswith("GTI_MACRO_RESIDENT")}
    env.update(GTI_TRACE_MACRO_UNITS="1", **settings)
    if engine is not None:
        env["GTI_MACRO_ENGINE"] = engine
    done = subprocess.run([GTI, *arguments], cwd=directory, env=env, text=True, capture_output=True,
                          timeout=60 * SCALE)
    text = done.stdout + done.stderr
    shown = "\n".join(line for line in text.splitlines() if not line.startswith("macro-"))
    return done.returncode, shown, set(re.findall(r"^macro-request .* engine=(\w+)", text, re.M)), text


def program(name, helper):
    directory = Path(name).resolve()
    directory.mkdir()
    (directory / "library.gti").write_text(HEAD + helper + MACRO)
    (directory / "main.gti").write_text(MAIN)
    return directory


COMPILE = ["main.gti", "--emit-mir", "-o", os.devnull, "--color=never", "--progress=never"]
accepted, refused = program("accepted", ACCEPTED), program("refused", REFUSED)
FRESH = {"GTI_MACRO_CACHE_NAMESPACE": secrets.token_hex(32), "GTI_MACRO_DISABLE_REPLAY": "1"}

# Unset is native, and the trace says so. Nothing else is accepted silently.
for engine, used in ((None, "aot"), ("aot", "aot"), ("interpreter", "interpreter")):
    code, shown, engines, text = run(COMPILE, accepted, engine, **FRESH)
    assert code == 0 and engines == {used}, (engine, code, text)
    assert ("macro-worker " in text) == (used == "aot"), (engine, text)
    assert ("macro-library " in text) == (used == "aot"), (engine, text)
for engine in ("", "jit", "AOT"):
    code, shown, engines, text = run(COMPILE, accepted, engine)
    assert code == 1 and f"gti: invalid GTI_MACRO_ENGINE '{engine}'" in shown and not engines, (engine, text)

# The engine's own settings are read with it: a bad one stops the default build
# as it stops an explicit one, and means nothing to the interpreter.
for name in ("GTI_MACRO_CACHE_BYTES", "GTI_MACRO_RESIDENT_WORKERS"):
    for engine in (None, "aot"):
        code, shown, engines, text = run(COMPILE, accepted, engine, **{name: "12x"})
        assert code == 1 and f"{name} must be a whole number" in shown and not engines, (engine, code, text)
    code, shown, engines, text = run(COMPILE, accepted, "interpreter", **{name: "12x"})
    assert code == 0 and engines == {"interpreter"}, text

# A macro the native engine has no form for. The text is the same however
# workers are used, and again on a second build: nothing was saved.
texts = set()
for resident in ("on", "off", "compare", "on"):
    code, shown, engines, text = run(COMPILE, refused, GTI_MACRO_RESIDENT=resident,
                                     GTI_MACRO_CACHE_NAMESPACE=FRESH["GTI_MACRO_CACHE_NAMESPACE"])
    assert code == 65 and engines == {"aot"}, (resident, code, text)
    assert "macro-replay" not in text and "macro-worker" not in text, (resident, text)
    texts.add(shown)
assert len(texts) == 1, texts
shown, = texts
assert "The native macro engine does not support procedural macro 'choose': procedural host: " in shown, shown
assert "It has no native form for something the macro uses." in shown and ESCAPE in shown, shown
code, shown, engines, text = run(COMPILE, refused, "interpreter")
assert code == 0 and engines == {"interpreter"}, text

# A host that cannot run native macros: the reason is about the host.
closed = Path("closed").resolve()
closed.mkdir(mode=0o500)
for temporary, reason in ((str(accepted / "absent"), "there is no temporary directory at TMPDIR="),
                          (str(closed), "cannot create a directory in ")):
    if temporary == str(closed) and os.geteuid() == 0:
        continue
    for resident in ("on", "off"):
        code, shown, engines, text = run(COMPILE, accepted, GTI_MACRO_RESIDENT=resident, TMPDIR=temporary,
                                         GTI_MACRO_DISABLE_CACHE="1")
        assert code == 65 and engines == {"aot"}, (temporary, code, text)
        assert ("The native macro engine could not run procedural macro 'choose': " + reason) in shown, shown
        assert "native form" not in shown and ESCAPE in shown, shown

# A used-up limit is the program's, in the interpreter's words.
limited = [*COMPILE, "--constexpr-steps", "40"]
native, interpreted = run(limited, accepted), run(limited, accepted, "interpreter")
assert native[0] == interpreted[0] == 65 and native[1] == interpreted[1], (native, interpreted)
assert "step limit exceeded" in native[1] and "GTI_MACRO_ENGINE" not in native[1], native[1]

# A project keeps the results of one engine from the other: a refused macro
# built once with the interpreter is still refused by default afterwards.
for name, helper in (("project", ACCEPTED), ("gap", REFUSED)):
    package = Path(name).resolve()
    (package / "src").mkdir(parents=True)
    (package / "gti.toml").write_text(f'manifest-version = 1\n[package]\nname = "{name}"\nversion = "0.1.0"\n')
    (package / "src/library.gti").write_text(HEAD + helper + MACRO)
    (package / "src/main.gti").write_text(MAIN)
    build = ["build", "--offline", "--color=never", "--progress=never"]
    for engine in ("interpreter", None, "interpreter", None):
        code, shown, engines, text = run(build, package, engine, **FRESH)
        used = engine or "aot"
        assert engines <= {used}, (name, engine, text)
        if helper is REFUSED and used == "aot":
            assert code != 0 and engines == {"aot"} and ESCAPE in shown, (name, code, text)
        else:
            assert code == 0, (name, engine, text)
    code, shown, engines, text = run(build, package, "interpreter" if helper is REFUSED else None, **FRESH)
    assert code == 0 and not engines, (name, text)
