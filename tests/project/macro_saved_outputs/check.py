"""Compare every file and message of a build with saving off, cold and warm.

GTI_TEST_RESIDENT selects resident libraries off (the default) or on."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

HOME = Path(pwd.getpwuid(os.geteuid()).pw_dir)
STORES = [HOME / f".gti-macro-{kind}-v1" for kind in ("producers", "libraries", "expansions")]
source = Path.cwd()
work = source / "work"  # Records name absolute paths, so every mode builds here.
# off: nothing is saved. warm: proofs and results are restored. libraries:
# proofs and native libraries are restored, and every request executes.
# no-libraries and no-proofs: the store has only the other of the two.
# A build without replay runs every invocation, so it keeps no expansion in the
# project's records either, and it saves the proof of every macro, where one
# with replay prepares only the macros it runs. The modes without replay are
# therefore compared with each other: executed-off saves nothing, executed-cold
# saves everything. Between off and executed-off everything but the records of
# reuse is the same (product).
MODES = {"off": {"GTI_MACRO_DISABLE_CACHE": "1"}, "cold": {}, "warm": {},
         "executed-off": {"GTI_MACRO_DISABLE_CACHE": "1", "GTI_MACRO_DISABLE_REPLAY": "1"},
         "executed-cold": {"GTI_MACRO_DISABLE_REPLAY": "1"},
         "libraries": {"GTI_MACRO_DISABLE_REPLAY": "1"},
         "no-libraries": {"GTI_MACRO_DISABLE_REPLAY": "1"},
         "no-proofs": {"GTI_MACRO_DISABLE_REPLAY": "1"}}
# The one file that saving adds: it names the cache directory for the proofs
# that only its own later builds may read.
LIFETIME = "app/build/gti/cache/macro-lifetime-v1"
WARNING = ("lib/src/helpers.gti", "int unchanged = n;", "mut int unchanged = n;")
OUTPUT = ("app/src/local.gti", "  if (nested<int>(1)",
          '  auto file = std::macro::caller().read("build/gti/absent.txt");\n  if (file || nested<int>(1)')
IMPORT = ("app/src/local.gti", "import std.syntax;", "import std.macro;\nimport std.syntax;")
ERROR = ("lib/src/helpers.gti", "int unchanged = n;", "int unchanged = missing;")
# A project without packages, compiled first as one file. That compile saves
# the same macro's proof but keeps none of the records a project build keeps.
ALONE = (("app/src/local.gti", "import lib;\n", ""), ("app/src/local.gti", "lib::value(4)", "limit(5)"),
         ("app/src/local.gti", "!= 11", "!= 14"),
         ("app/src/main.gti", "import lib;\n", ""), ("app/src/main.gti", "lib::value(", "limit("),
         ("app/src/main.gti", " + lib::answer() + lib::again() +\n         same!({5}) - 120", " - 67"))
CASES = {"clean": (), "warned": (WARNING, OUTPUT, IMPORT), "rejected": (ERROR,), "audited": (),
         "direct": ALONE, "seeded": ()}
# The second build of a project calls the packaged macro with a new input.
EDIT = ("app/src/main.gti", "same!({5})", "same!({3 + 2})")


def edit(path, old, new):
    text = (work / path).read_text()
    assert old in text, (path, old)
    (work / path).write_text(text.replace(old, new))


# The macro and the ordinary code of the application evaluate the same constants
# of a package. In the second program only the macro asks for a native layout.
SHARED = """export constexpr int total(int n) { mut int t = 0; for (mut int i = 0; i < n; i++) { t += i; } return t; }
export constexpr int twice<T>(T v) { return 2 * int(sizeof(T)); }
export constexpr int inner<T>(T v) { constexpr int base = total(4); return base + int(sizeof(T)); }
export struct Pair<T> { T first; T second; constexpr Pair(T a, T b) : first(a), second(b) {} };
export constexpr int measured<T>(T v) { constexpr int base = total(4); return base + int(sizeof(Pair<T>)); }
"""
MACRO = """export module local;
import std.syntax;
import lib;
export #macro(proc) std::syntax::expr count(std::syntax::tokens input) {
  int n = int(std::syntax::size(input));
  %s
  return std::syntax::parse(std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64));
}
"""
AROUND = """int %s<T>(T v) { constexpr int a = total(4); constexpr int b = twice<int>(3);
  constexpr int c = total(%d); constexpr int d = twice<int64_t>(%di64);
  static_assert(total(4) == 6); return a + b + c + d + int(sizeof(T)); }
"""
REFUSE = "return std::syntax::fail(std::syntax::location(input, 0u64, 1u64), \"wrong\");"
PROGRAMS = {"reanalysis": """constexpr int a = total(4); constexpr int b = twice<int>(3);
  if (a + b + total(n) + inner<int>(1) == 0) """ + REFUSE,
            "layout": "if (measured<int>(1) + total(n) == 0) " + REFUSE}


def application(name):
    fresh(())
    (work / "lib/src/lib.gti").write_text("export module main;\n" + SHARED)
    (work / "app/src/local.gti").write_text(MACRO % PROGRAMS[name])
    (work / "app/src/main.gti").write_text(
        'import lib;\nimport "local.gti";\n' + AROUND % ("early", 5, 5) +
        "int main() { int all = early<int>(1) + count!({42}) + late<int>(1) + late<int64_t>(1i64);\n"
        "  return all - 188; }\n" + AROUND % ("late", 6, 6))


def fresh(edits):
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    for part in ("app", "lib"):
        shutil.copytree(source / part, work / part)
    for change in edits:
        edit(*change)


def files():
    """Every file but LIFETIME by path. A checked-library record also lists the identity and
    times of the files it read; keep their sizes and names."""
    result = {}
    for path in sorted(work.rglob("*")):
        if path.is_file() and path != work / LIFETIME:
            data = path.read_bytes()
            if "checked-v1" in path.parts:
                data = re.sub(rb"(?m)^\d+ (\d+) \d+ \d+ \d+ /", rb"\1 /", data)
                data = data.split(b"\n", 3)[0::3]
            result[str(path.relative_to(work))] = data
    return result


def build(namespace, settings, case, command=("build", "app"), compiler=sys.argv[1]):
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_MACRO")}
    env.update(GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_MACRO_RESIDENT=RESIDENT,
               GTI_MACRO_RESIDENT_IDLE="0", **settings)
    if case == "direct":
        subprocess.run([sys.argv[1], "src/main.gti", "--emit-mir", "-o", os.devnull],
                       cwd=work / "app", env=env, check=True, capture_output=True, timeout=60)
    options = ["--raw-pointer-audit=warn"] if case == "audited" else []
    result = subprocess.run([compiler, *command, "-v", "--offline", "--jobs", "1",
                             "--progress=never", "--color=never", *options],
                            cwd=work / "app", env=env, text=True, capture_output=True, timeout=60)
    log = result.stdout + result.stderr
    # Staging directories carry a process identity. The work counters count
    # what saving avoids.
    log = re.sub(r"(gti-stage-)[\d-]+", r"\1", log)
    report = [line for line in log.splitlines()
              if not re.match(r"macro-|project-replay|gti: work:", line)]
    states = set(re.findall(r"^macro-proof .* state=(\w+)", log, re.M)) - {"memory"}
    images.clear()
    found = re.findall(r"^macro-library request=\d+ key=(\w+) state=(\w+) .*?(?: mode=(\w+) resident_key=[0-9a-f]{64})?$",
                       log, re.M)
    assert len(found) == log.count("\nmacro-library ") + log.startswith("macro-library "), log
    first = set()
    for key, state, resident in found:
        assert (resident or "off") == RESIDENT, (key, state, resident)
        # With resident libraries a later request for a key in this process
        # finds the image the first one read or compiled.
        if state == "resident":
            assert RESIDENT == "on" and key in first, (key, state)
            continue
        assert key not in first or RESIDENT == "off" or key == "unavailable", (key, state)
        first.add(key)
        images.add(state)
    return result.returncode, report, states


def product(report, written):
    """What a build tells and makes, without its records of reuse: the line of
    the build cache, which counts reuse, the cache, and the package file, which
    holds the expansions the next build may reuse."""
    return ([line for line in report if not line.startswith("gti: cache ")],
            {path: data for path, data in written.items()
             if not path.startswith("app/build/gti/cache/") and not path.endswith(".gtilib")})


images = set()  # What the last build found of its native libraries.
RESIDENT = "off"


def proofs(namespace, project=False):
    """The proofs any build may read, or those of one project's cache."""
    return [path for path in (STORES[0] / namespace).glob("*")
            if path.name.startswith("project-") == project]


def shared(namespace):
    return {path.name: path.read_bytes() for path in proofs(namespace)}


# What an earlier build can leave below build/gti that this one reads while it
# analyses the program.
RECORDS = {"parsed bodies": "parsed-bodies-v1/*",
           "evaluations": "verified-units-v1/*.evaluations",
           "constant programs": "staged-macros-v1/*.constexpr",
           "macro programs": "staged-macros-v1/*",
           "receipts and HIR": "frontend-v3/*",
           "application records": "records-v1/*",
           "checked libraries": "checked-v1/*"}
RECORDS = {kind: f"cache/{pattern}" for kind, pattern in RECORDS.items()}
RECORDS["compiled packages"] = "packages/**/*"


def records():
    """A clean build saves its proofs, also when it reads back what it wrote.
    With one kind of record from an earlier build present, none is saved."""
    namespaces = [secrets.token_hex(32)]
    try:
        fresh(())
        status, report, states = build(namespaces[0], {}, "records")
        assert status == 0 and len(proofs(namespaces[0])) >= 2, "\n".join(report)
        cache = work / "app/build/gti"
        kept = source / "kept"
        shutil.rmtree(kept, ignore_errors=True)
        shutil.copytree(cache, kept)
        for kind, pattern in RECORDS.items():
            found = [path for path in kept.glob(pattern) if path.is_file()]
            assert found, (kind, [str(path.relative_to(kept)) for path in kept.rglob("*")])
            fresh(())
            edit(*EDIT)
            for path in found:
                target = cache / path.relative_to(kept)
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(path, target)
            namespaces.append(secrets.token_hex(32))
            status, report, states = build(namespaces[-1], {}, "records")
            assert status == 0 and "miss" in states, "\n".join(report)
            assert not proofs(namespaces[-1]), kind
            assert proofs(namespaces[-1], True) and (work / LIFETIME).is_file(), kind
    finally:
        for namespace in namespaces:
            for store in STORES:
                shutil.rmtree(store / namespace, ignore_errors=True)


def project():
    """A build with earlier records keeps its proofs for later builds with the
    same cache directory. None of it reaches the proofs any build may read."""
    global work
    namespace = secrets.token_hex(32)
    store = STORES[0] / namespace
    home = work

    # Every macro runs, so every proof is needed. The build that does replay
    # what is unchanged is checked on its own below.
    def run(expected, **options):
        status, report, states = build(namespace, options.pop("settings", MODES["executed-cold"]), "project", **options)
        assert status == 0 and states == expected, (states, "\n".join(report))

    try:
        fresh(())
        edit(*EDIT)
        run({"miss"})
        clean = shared(namespace)
        # One in the package, and two in the application, which calls it as well.
        assert len(clean) == 3 and not proofs(namespace, True) and not (work / LIFETIME).exists()
        for kind in STORES:
            shutil.rmtree(kind / namespace)

        # Replay leaves out the macro the edit does not touch, so only the
        # edited invocation's proof is prepared and saved.
        fresh(())
        run({"bypass"}, settings=MODES["off"])
        edit(*EDIT)
        run({"miss"}, settings=MODES["cold"])
        assert len(proofs(namespace, True)) == 1, proofs(namespace, True)
        for kind in STORES:
            shutil.rmtree(kind / namespace)

        # Edits of the caller restore the proofs, one file for each macro.
        fresh(())
        run({"bypass"}, settings=MODES["off"])
        assert not (work / LIFETIME).exists()
        edit(*EDIT)
        run({"miss"})
        own = {path.name for path in proofs(namespace, True)}
        lifetime = (work / LIFETIME).read_bytes()
        assert len(own) == 2 and len(lifetime) == 32, own
        edit("app/src/main.gti", "same!({3 + 2})", "same!({4 + 1})")
        run({"hit"})
        # A macro prepared beside a restored one is the project's as well.
        proofs(namespace, True)[0].unlink()
        edit("app/src/main.gti", "same!({4 + 1})", "same!({5 + 0})")
        run({"hit", "miss"})
        # An edit of a macro replaces its proof.
        edit("app/src/local.gti", "limit(4) != 8", "limit(5) != 10")
        run({"miss"})
        assert {path.name for path in proofs(namespace, True)} == own and not shared(namespace)
        assert (work / LIFETIME).read_bytes() == lifetime

        # A clean build with these and their libraries, even under the names it
        # asks for, prepares its own proofs, and they are the same as without.
        planted = max(proofs(namespace, True), key=lambda path: path.stat().st_size).read_bytes()
        for name in clean:
            (store / name).write_bytes(planted)
            (store / name).chmod(0o600)
        fresh(())
        edit(*EDIT)
        run({"miss"}, settings=MODES["libraries"])
        assert images == {"hit"}, images
        assert shared(namespace) == clean and not (work / LIFETIME).exists()

        # A proof for any build is not the project's under the project's name.
        def again():
            """The project as it is after its first build with earlier records."""
            fresh(())
            run({"bypass"}, settings=MODES["off"])
            edit(*EDIT)
            for name in shared(namespace):
                (store / name).unlink()
            run({"miss"})
            edit("app/src/main.gti", "same!({3 + 2})", "same!({4 + 1})")

        again()
        for path in proofs(namespace, True):
            path.write_bytes(max(clean.values(), key=len))
        run({"miss"})
        edit("app/src/main.gti", "same!({4 + 1})", "same!({5 + 0})")
        run({"hit"})
        # Nor does one outlive the cache directory, or its contents alone.
        cache = work / "app/build/gti/cache"
        for contents in (False, True):
            again()
            assert (work / LIFETIME).read_bytes() != lifetime
            shutil.rmtree(cache)
            if contents:
                cache.mkdir()
            run({"miss"})
        # Nor does a copy of the project elsewhere have it.
        again()
        work = home.with_name("moved")
        shutil.rmtree(work, ignore_errors=True)
        shutil.copytree(home, work)
        run({"miss"})
        shutil.rmtree(work)
        work = home
        run({"hit"})
        # Nor another compiler.
        edit("app/src/main.gti", "same!({4 + 1})", "same!({5 + 0})")
        other = source / "other" / Path(sys.argv[1]).name
        other.parent.mkdir(exist_ok=True)
        shutil.copy2(sys.argv[1], other)
        if sys.platform == "darwin":
            subprocess.run(["codesign", "--force", "--sign", "-", "--identifier", "other", other],
                           check=True, capture_output=True)
        else:
            with other.open("ab") as image:
                image.write(b"other")
        run({"miss"}, compiler=str(other))
        assert not shared(namespace)
    finally:
        work = home
        shutil.rmtree(source / "other", ignore_errors=True)
        for kind in STORES:
            shutil.rmtree(kind / namespace, ignore_errors=True)


def restored():
    """What a build writes and reports is the same with the project's proofs."""
    for name in PROGRAMS:
        namespace = secrets.token_hex(32)
        try:
            expected = []
            for mode in ("off", "cold"):
                application(name)
                for step, new in enumerate(("{42}", "{41 + 1}", "{40 + 2}")):
                    if step:
                        edit("app/src/main.gti", old, new)
                    old = new
                    status, report, states = build(namespace, MODES[mode if step else "off"], "restored")
                    assert status == 0, "\n".join(report)
                    app, = (path for path in (work / "app/build/gti/dev").rglob("app") if path.is_file())
                    expected.append((report, files(), subprocess.run([app]).returncode))
                    if mode == "off":
                        continue
                    # Any build may read none, so the second finds the project's.
                    assert states == [{"bypass"}, {"miss"}, {"hit"}][step], (name, step, states)
                    assert bool(proofs(namespace, True)) == bool(step) and not proofs(namespace)
                    was, now = expected[step], expected[-1]
                    assert was[0] == now[0] and was[2] == now[2] == 0, (name, step, was[0], was[2], now[0], now[2])
                    changed = [path for path in was[1].keys() | now[1].keys() if was[1].get(path) != now[1].get(path)]
                    assert not changed, (name, step, changed)
        finally:
            for store in STORES:
                shutil.rmtree(store / namespace, ignore_errors=True)


# One project, its package beside its sources, whose builds keep their build
# directory: the ordinary constants of the package are stored and restored.
KEPT = {"gti.toml": """manifest-version = 1
[package]
name = "app"
version = "1.0.0"
[dependencies]
lib = { path = "lib" }
[targets.app]
kind = "executable"
root = "src/main.gti"
""", "lib/gti.toml": """manifest-version = 1
[package]
name = "lib"
version = "1.0.0"
[modules]
lib = "src/lib.gti"
[targets.lib]
kind = "gti-library"
root = "src/lib.gti"
library-profile = "package"
""", "lib/src/lib.gti": "export module lib;\n" + SHARED,
        "src/macro.gti": (MACRO % PROGRAMS["reanalysis"]).replace("module local;", "module app.macro;"),
        "src/main.gti": 'import lib;\nimport "macro.gti";\nimport std.io;\n' + AROUND % ("early", 5, 5) +
        "int main() { std::println(early<int>(1) + count!({42}) + late<int>(1) + late<int64_t>(1i64)); return 0; }\n" +
        AROUND % ("late", 6, 6)}


def validated():
    """Under GTI_COMPILER_VALIDATION as well, saving from the first build on
    changes nothing a build writes. A restored ordinary constant is checked
    again there, without recording what a build without the check would not."""
    namespace = secrets.token_hex(32)
    kept = work / "kept"
    shutil.rmtree(work, ignore_errors=True)
    for path, text in KEPT.items():
        (kept / path).parent.mkdir(parents=True, exist_ok=True)
        (kept / path).write_text(text)
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_MACRO")}
    env.update(GTI_MACRO_ENGINE="aot", GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_COMPILER_VALIDATION="1",
               GTI_MACRO_RESIDENT=RESIDENT, GTI_MACRO_RESIDENT_IDLE="0")
    try:
        for step in ("first", "edited", "back"):
            if step != "first":
                main = kept / "src/main.gti"
                calls = ("count!({42})", "count!({41 + 1})")
                text = main.read_text()
                main.write_text(text.replace(*calls) if step == "edited" else text.replace(*reversed(calls)))
            built = {}
            for saving in ("off", "on"):
                if (kept / f"build-{saving}").exists():
                    (kept / f"build-{saving}").rename(kept / "build")
                settings = {"GTI_PACKAGE_CACHE": str(kept / f"packages-{saving}"), **MODES["off" if saving == "off" else "cold"]}
                result = subprocess.run([sys.argv[1], "build", "--offline", "--progress=never", "--color=never"],
                                        cwd=kept, env={**env, **settings}, text=True, capture_output=True, timeout=120)
                assert result.returncode == 0, result.stdout + result.stderr
                built[saving] = {str(path.relative_to(kept / "build")): path.read_bytes()
                                 for path in sorted((kept / "build/gti/cache").rglob("*"))
                                 if path.is_file() and "checked-v1" not in path.parts and path.name != Path(LIFETIME).name}
                (kept / "build").rename(kept / f"build-{saving}")
            changed = [(path, len(built["off"].get(path, b"")), len(built["on"].get(path, b"")))
                       for path in sorted(built["off"].keys() | built["on"].keys())
                       if built["off"].get(path) != built["on"].get(path)]
            assert not changed, (step, changed)
    finally:
        shutil.rmtree(work, ignore_errors=True)
        for store in STORES:
            shutil.rmtree(store / namespace, ignore_errors=True)


def targets():
    """A target built second restores what the first one recorded. Its proofs
    are those of a build of that target alone, also of a macro of its own that
    uses another constant."""
    namespace = secrets.token_hex(32)
    saved = []
    try:
        for selected in ((), ("second",)):
            fresh(())
            app = work / "app"
            for name in ("first", "second"):
                with (app / "gti.toml").open("a") as manifest:
                    manifest.write(f'\n[targets.{name}]\nkind = "test"\nroot = "src/{name}.gti"\n')
                if name == "second":
                    local = (app / "src/local.gti").read_text()
                    for old, new in (("module local;", "module other;"), ("!= 11", "!= 13"),
                                     ("= lib::value(4);", "= lib::value(4) + 2;")):
                        assert old in local, old
                        local = local.replace(old, new)
                    (app / "src/other.gti").write_text(local)
                (app / f"src/{name}.gti").write_text(
                    (app / "src/main.gti").read_text().replace("int main()", "int total()")
                    .replace("local.gti", "local.gti" if name == "first" else "other.gti")
                    + "\n[[test]] void runs() { int sum = total(); }\n")
            status, report, states = build(namespace, {}, "targets", ("test", *selected))
            assert status == 0, "\n".join(report)
            saved.append({path.name: path.read_bytes() for path in proofs(namespace)})
            for store in STORES:
                shutil.rmtree(store / namespace, ignore_errors=True)
        both, alone = saved
        assert alone and len(both) > len(alone), (len(both), len(alone))
        assert all(both.get(name) == proof for name, proof in alone.items()), [
            (name, len(proof), len(both.get(name, b""))) for name, proof in alone.items()]
    finally:
        for store in STORES:
            shutil.rmtree(store / namespace, ignore_errors=True)


def run(case):
    if case in ("records", "targets", "project", "restored", "validated"):
        {"restored": restored, "records": records, "targets": targets, "project": project,
         "validated": validated}[case]()
        return
    # clean-early and clean-late split the clean case's modes in two, each
    # in its own transcript to keep it under half its time limit. The first
    # mode a run builds with replay, and the first without, is the one the
    # others of its kind must equal; clean-late builds cold for the stores its
    # later modes read.
    modes = {"clean-early": ("off", "cold", "warm", "executed-off"),
             "clean-late": ("executed-off", "executed-cold", "libraries", "no-libraries", "no-proofs")}.get(case, tuple(MODES))
    case = "clean" if case.startswith("clean-") else case
    edits = CASES[case]
    namespace = secrets.token_hex(32)
    try:
        kept_by = {}  # Whether replay is on: what the first such mode wrote.
        for mode in modes:
            settings = MODES[mode]
            expected = kept_by.get("GTI_MACRO_DISABLE_REPLAY" in settings)
            if case == "seeded" and mode == "cold":
                # A project that already holds records saves no proof: the
                # next build, which starts with none, prepares its own.
                fresh(edits)
                assert build(namespace, MODES["off"], case)[0] == 0
                edit(*EDIT)
                status, report, states = build(namespace, settings, case)
                assert status == 0 and "miss" in states, "\n".join(report)
                assert not proofs(namespace)
            if mode == "executed-off":
                # A package built with replay holds other records, so other
                # proofs rest on it. Start without them.
                for store in STORES:
                    shutil.rmtree(store / namespace, ignore_errors=True)
            if mode == "no-libraries":
                shutil.rmtree(STORES[1] / namespace, ignore_errors=True)
            if mode == "no-proofs":
                kept = shared(namespace)
                shutil.rmtree(STORES[0] / namespace)
            fresh(edits)
            seen = []
            for step in ("fresh", "edited")[:2 if case == "clean" else 1]:
                if step == "edited":
                    edit(*EDIT)
                status, report, states = build(namespace, settings, case)
                assert status == (65 if case == "rejected" else 0), "\n".join(report)
                # Only a build that starts without records saves proofs for
                # every build. A library is no proof: without one the macro is
                # verified again, and its proof is the same.
                assert mode not in ("warm", "libraries", "no-libraries") or step == "edited" or "miss" not in states, states
                if step == "fresh" and case != "rejected":
                    assert not (work / LIFETIME).exists(), mode
                    assert mode != "no-libraries" or "miss" in images, images
                    assert mode != "no-proofs" or images == {"hit"} and states == {"miss"}, (images, states)
                    assert mode != "no-proofs" or shared(namespace) == kept
                seen.append((report, files()))
            if expected is None:
                kept_by["GTI_MACRO_DISABLE_REPLAY" in settings] = seen
                built = "\n".join(line for report, _ in seen for line in report)
                # The fixture must reach what it compares.
                needed = {"clean": ("compiled procedural macro program",),
                          "warned": ("GTI-S2096", "GTI-S2142"),
                          "rejected": ("GTI-S2001", "GTI-S2124"),
                          "audited": (), "direct": (), "seeded": ()}[case]
                assert all(text in built for text in needed), built
                if len(kept_by) == 2:
                    for step, (replayed, executed) in enumerate(zip(kept_by[False], kept_by[True], strict=True)):
                        was, now = product(*replayed), product(*executed)
                        assert was[0] == now[0], (case, step, sorted(set(was[0]) ^ set(now[0])))
                        assert was[1] == now[1], (case, step, [path for path in sorted(was[1].keys() | now[1].keys())
                                                               if was[1].get(path) != now[1].get(path)])
                        assert case == "rejected" or any(path.endswith("/app") for path in now[1]), sorted(now[1])
                continue
            for step, (was, now) in enumerate(zip(expected, seen)):
                told = sorted(set(was[0]) ^ set(now[0])) or was[0] != now[0]
                assert not told, "\n".join([case, mode, str(step), str(told)])
                changed = [(path, len(was[1].get(path, "")), len(now[1].get(path, "")))
                           for path in sorted(was[1].keys() | now[1].keys())
                           if was[1].get(path) != now[1].get(path)]
                assert not changed, (case, mode, step, changed)
        if case != "rejected":
            app, = (path for path in (work / "app/build/gti/dev").rglob("app") if path.is_file())
            assert subprocess.run([app]).returncode == 0
    finally:
        for store in STORES:
            shutil.rmtree(store / namespace, ignore_errors=True)


# Resident libraries off here, on in macro_saved_outputs_resident.
for RESIDENT in (os.environ.get("GTI_TEST_RESIDENT", "off"),):
    assert RESIDENT in ("off", "on"), RESIDENT
    for case in sys.argv[2:]:
        run(case)
