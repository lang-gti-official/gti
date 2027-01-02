"""Compare every file and message of a build with saving off, cold and warm.

GTI_TEST_RESIDENT selects resident libraries off (the default) or on.

A build saves no macro proof yet, so what is saved is native libraries and results."""
import hashlib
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
stamps = Path(os.environ.get("GTI_VERIFIED_STAMP_ROOT", "/tmp")) / f"gti-verified-functions-{os.geteuid()}"
source = Path.cwd()
work = source / "work"  # Records name absolute paths, so every mode builds here.
# A file that gets one line for each case that passed and each repeat. No build sees its name.
REPEATS = os.environ.pop("MACRO_SAVED_REPEATS", None)
ATTEMPTS = 3  # Three take 11 of the 20 seconds of CPU a transcript of tests/project has.
# off: nothing is saved. warm: results are restored. libraries: native
# libraries are restored, and every request executes. no-libraries: they are
# deleted first.
# A build without replay runs every invocation, so it keeps no expansion in the
# project's records either. The modes without replay are
# therefore compared with each other: executed-off saves nothing, executed-cold
# saves everything. Between off and executed-off everything but the records of
# reuse is the same (product).
MODES = {"off": {"GTI_MACRO_DISABLE_CACHE": "1"}, "cold": {}, "warm": {},
         "executed-off": {"GTI_MACRO_DISABLE_CACHE": "1", "GTI_MACRO_DISABLE_REPLAY": "1"},
         "executed-cold": {"GTI_MACRO_DISABLE_REPLAY": "1"},
         "libraries": {"GTI_MACRO_DISABLE_REPLAY": "1"},
         "no-libraries": {"GTI_MACRO_DISABLE_REPLAY": "1"}}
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
# of a package.
SHARED = """export constexpr int total(int n) { mut int t = 0; for (mut int i = 0; i < n; i++) { t += i; } return t; }
export constexpr int twice<T>(T v) { return 2 * int(sizeof(T)); }
export constexpr int inner<T>(T v) { constexpr int base = total(4); return base + int(sizeof(T)); }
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
PROGRAM = """constexpr int a = total(4); constexpr int b = twice<int>(3);
  if (a + b + total(n) + inner<int>(1) == 0) """ + REFUSE


def tell(line):
    """One line for the reader and, in one write, for the file of REPEATS."""
    print(line, flush=True)
    if REPEATS:
        file = os.open(REPEATS, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o600)
        try:
            os.write(file, (line + "\n").encode())
        finally:
            os.close(file)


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


def build(namespace, settings, case, command=("build", "app"), compiler=sys.argv[1], *, check_producers=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_MACRO")}
    env.update(GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_MACRO_RESIDENT=RESIDENT,
               GTI_MACRO_RESIDENT_IDLE="0", **settings)
    if case == "direct":
        subprocess.run([sys.argv[1], "src/main.gti", "--emit-mir", "-o", os.devnull],
                       cwd=work / "app", env=env, check=True, capture_output=True, timeout=60)
    options = ["--raw-pointer-audit=warn"] if case == "audited" else []
    held, bare = staged(work / "app/build"), unstamped(work / "app/build")
    result = subprocess.run([compiler, *command, "-v", "--offline", "--jobs", "1",
                             "--progress=never", "--color=never", *options],
                            cwd=work / "app", env=env, text=True, capture_output=True, timeout=60)
    LOST[:] = [("", *program) for program in stored(work / "app/build", held) + bare] if held else []
    log = result.stdout + result.stderr
    if check_producers:
        # One command, two frontend invocations. The package's 'same' also
        # runs in the application, alongside the application's own 'local'.
        # Join by request, since library residence and replay are independent.
        requests = {request: (name, producer) for request, producer, name in re.findall(
            r"^macro-request request=(\d+) producer=([a-f0-9]{64}) name=(\S+)", log, re.M)}
        proofs = re.findall(r"^macro-proof request=(\d+) state=(\w+) staged=(\d)", log, re.M)
        prepared = [requests[key] for key, _, staged in proofs if staged == "1"]
        assert {name for name, _ in prepared} == {"local", "same"}, (prepared, proofs)
        assert len(set(requests.values())) == 2 and len(requests) == len(proofs), (requests, proofs)
        assert any(state == "memory" and requests[key][0] == "same"
                   for key, state, _ in proofs), (requests, proofs)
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


def messages(report):
    """The errors, warnings and notes of a build."""
    return [line for line in report if re.search(r":\d+:\d+: (error|warning|note)", line)]


LOST = []  # What the last build lost of the records it held before.
images = set()  # What the last build found of its native libraries.
RESIDENT = "off"


def proofs(namespace):
    return list((STORES[0] / namespace).glob("*"))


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
        "src/macro.gti": (MACRO % PROGRAM).replace("module local;", "module app.macro;"),
        "src/main.gti": 'import lib;\nimport "macro.gti";\nimport std.io;\n' + AROUND % ("early", 5, 5) +
        "int main() { std::println(early<int>(1) + count!({42}) + late<int>(1) + late<int64_t>(1i64)); return 0; }\n" +
        AROUND % ("late", 6, 6)}


def validated():
    """Under GTI_COMPILER_VALIDATION as well, saving from the first build on
    changes nothing a build writes. A restored ordinary constant is checked
    again there, without recording what a build without the check would not.

    A build may lose a staged program an earlier one stored. The stamps that
    attest them are in a bounded directory all the user's projects share, and
    two constants can have one place in the project's own store. The build then
    lowers the program again and records receipts that a build which restored
    it does not. No edit here changes a staged program, so a build that stores
    one after the first step lost it. If only that can have made a difference, compare
    another project, whose records have other places. Returns the repeats."""
    for repeats in range(ATTEMPTS):
        found = compare_kept(work / f"kept-{repeats}")
        if not found:
            return repeats
        step, changed, lost = found
        assert explained([path for path, _, _ in changed], lost), found
        if repeats + 1 < ATTEMPTS:
            tell(f"repeat validated step={step} changed={changed} lost={lost}")
    raise AssertionError(found)


def staged(build):
    """The files of the project's staged programs. Storing one replaces its file."""
    return {(path.name, path.stat().st_ino, path.stat().st_mtime_ns)
            for path in (build / "gti/cache/staged-macros-v1").glob("*")}


def stamped(path):
    """Whether a stamp attests the record. Its place names all but one digit."""
    digest = hashlib.sha256(path.read_bytes()).hexdigest().encode()
    slots = (Path(stamps, path.stem + digit + (path.suffix or ".macro")) for digit in "0123456789abcdef")
    return any(slot.is_file() and slot.read_bytes()[64:] == digest for slot in slots)


def unstamped(build):
    """The evaluations and receipts a build cannot use, as it has no stamp for them."""
    lost = [path for path in (build / "gti/cache/verified-units-v1").glob("*.evaluations") if not stamped(path)]
    for path in (build / "gti/cache/frontend-v3").glob("*"):
        slot = Path(stamps, path.name[:3])
        if not slot.is_file() or not slot.read_bytes().startswith(path.name.encode()):
            lost.append(path)
    return [(path.name, "no stamp") for path in lost]


def stored(build, held):
    """The staged programs a build stored, given those it held, each with how.
    A constant has one place, so its file is replaced. A macro has four, so it
    gets a second file with the same bytes, and the first one has no stamp."""
    programs = build / "gti/cache/staged-macros-v1"
    names = {name for name, *_ in held}

    def how(name):
        same = [programs / old for old in names if (programs / old).read_bytes() == (programs / name).read_bytes()]
        second = "." not in name and name not in names and same and not any(map(stamped, same))
        return "second" if second else "again" if name in names else "new"
    return [(name, how(name)) for name, *_ in sorted(staged(build) - held)]


def explained(paths, lost, was=(), now=()):
    """Whether lost records can be all that made these files and
    reports differ: of a report, only what the line of the cache says after
    its first clause, which counts reuse."""
    def told(report):
        return [line.split(";")[0] if line.startswith("gti: cache ") else line for line in report]
    return any(how != "new" for *_, how in lost) and told(was) == told(now) and all("gti/cache/frontend-v3/" in path or
                              any(how == "second" and path.endswith("gti/cache/staged-macros-v1/" + name) or
                                  how == "no stamp" and path.endswith("gti/cache/verified-units-v1/" + name) for _, name, how in lost)
                              for path in paths)


def compare_kept(kept):
    """The first step whose caches differ, what differs with its sizes, and
    the staged programs the builds of that step stored again."""
    namespace = secrets.token_hex(32)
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
            built, lost = {}, []
            for saving in ("off", "on"):
                held = staged(kept / f"build-{saving}")
                if (kept / f"build-{saving}").exists():
                    (kept / f"build-{saving}").rename(kept / "build")
                settings = {"GTI_PACKAGE_CACHE": str(kept / f"packages-{saving}"), **MODES["off" if saving == "off" else "cold"]}
                result = subprocess.run([sys.argv[1], "build", "--offline", "--progress=never", "--color=never"],
                                        cwd=kept, env={**env, **settings}, text=True, capture_output=True, timeout=120)
                assert result.returncode == 0, result.stdout + result.stderr
                if step != "first":
                    lost += [(saving, *program) for program in stored(kept / "build", held)]
                built[saving] = {str(path.relative_to(kept / "build")): path.read_bytes()
                                 for path in sorted((kept / "build/gti/cache").rglob("*"))
                                 if path.is_file() and "checked-v1" not in path.parts and path.name != Path(LIFETIME).name}
                (kept / "build").rename(kept / f"build-{saving}")
            changed = [(path, len(built["off"].get(path, b"")), len(built["on"].get(path, b"")))
                       for path in sorted(built["off"].keys() | built["on"].keys())
                       if built["off"].get(path) != built["on"].get(path)]
            if changed:
                return step, changed, lost
        return None
    finally:
        shutil.rmtree(work, ignore_errors=True)
        for store in STORES:
            shutil.rmtree(store / namespace, ignore_errors=True)


def difference(expected, seen):
    """The first step where two modes differ, as compare_restored."""
    for step, (was, now) in enumerate(zip(expected, seen)):
        changed = [(path, len(was[1].get(path, "")), len(now[1].get(path, "")))
                   for path in sorted(was[1].keys() | now[1].keys())
                   if was[1].get(path) != now[1].get(path)]
        if changed or was[0] != now[0]:
            return step, changed, was[2] + now[2], was[0], now[0]
    return None


def run(case):
    """Returns how often the case was repeated, None for never."""
    if case == "validated":
        return validated()
    # clean-early and clean-late split the clean case's modes in two, each
    # in its own transcript to keep it under half its time limit. The first
    # mode a run builds with replay, and the first without, is the one the
    # others of its kind must equal; clean-late builds cold for the stores its
    # later modes read.
    modes = {"clean-early": ("off", "cold", "warm", "executed-off"),
             "clean-late": ("executed-off", "executed-cold", "libraries", "no-libraries")}.get(case, tuple(MODES))
    named, case = case, "clean" if case.startswith("clean-") else case
    edits = CASES[case]
    namespace = secrets.token_hex(32)
    repeats = 0

    def builds(mode, again=False):
        """What each build of one mode reports, writes, and lost."""
        settings = MODES[mode]
        if case == "seeded" and mode == "cold":
            # A project that already holds records.
            fresh(edits)
            assert build(namespace, MODES["off"], case)[0] == 0
            edit(*EDIT)
            status, report, states = build(namespace, settings, case)
            assert status == 0, "\n".join(report)
        if again and mode in ("cold", "executed-cold") or not again and mode == "executed-off":
            # A package built with replay holds other records, so other
            # proofs rest on it. Start without them, as a cold build does.
            for store in STORES:
                shutil.rmtree(store / namespace, ignore_errors=True)
        if mode == "no-libraries":
            shutil.rmtree(STORES[1] / namespace, ignore_errors=True)
        fresh(edits)
        seen = []
        for step in ("fresh", "edited")[:2 if case == "clean" else 1]:
            if step == "edited":
                edit(*EDIT)
            status, report, states = build(
                namespace, settings, case,
                check_producers=(case == "clean" and step == "fresh" and
                                 mode in ("off", "cold", "executed-off", "executed-cold")))
            assert status == (65 if case == "rejected" else 0), "\n".join(report)
            # A build saves no proof yet: it verifies every macro again.
            assert states <= {"bypass"}, states
            assert not proofs(namespace)
            if step == "fresh" and case != "rejected":
                assert not (work / LIFETIME).exists(), mode
                assert mode != "no-libraries" or "miss" in images, images
            seen.append((report, files(), [(mode, *program[1:]) for program in LOST]))
        return seen

    def once_more(step, changed, lost, was=(), now=()):
        """Builds the modes again that lost a program, if that explains the
        difference. A transcript's time has room for two in each case."""
        nonlocal repeats
        lossy = sorted({mode for mode, *_ in lost})
        found = (named, step, changed, lost, sorted(set(was) ^ set(now)))
        assert explained([path for path, _, _ in changed], lost, was, now) and len(rebuilt) + len(lossy) <= 2, found
        rebuilt.extend(lossy)
        repeats += 1
        tell(f"repeat {named} step={step} changed={changed} lost={lost} reports={found[-1]}")
        return {mode: builds(mode, again=True) for mode in lossy}

    rebuilt = []
    try:
        kept_by, first = {}, {}  # Whether replay is on: what the first such mode wrote, and which it is.
        for mode in modes:
            replay = "GTI_MACRO_DISABLE_REPLAY" in MODES[mode]
            expected = kept_by.get(replay)
            seen = builds(mode)
            if expected is None:
                # The fixture must reach what it compares.
                needed = {"clean": (),
                          "warned": ("GTI-S2096", "GTI-S2142"),
                          "rejected": ("GTI-S2001", "GTI-S2124"),
                          "audited": (), "direct": (), "seeded": ()}[case]
                while not all(text in (built := "\n".join(line for report, *_ in seen for line in report)) for text in needed):
                    assert any(lost for *_, lost in seen), built
                    seen = once_more("reach", [], seen[-1][2])[mode]
                kept_by[replay] = seen
                first[replay] = mode
                if len(kept_by) == 2:
                    for step, (replayed, executed) in enumerate(zip(kept_by[False], kept_by[True], strict=True)):
                        was, now = product(*replayed[:2]), product(*executed[:2])
                        assert was[0] == now[0], (case, step, sorted(set(was[0]) ^ set(now[0])))
                        assert was[1] == now[1], (case, step, [path for path in sorted(was[1].keys() | now[1].keys())
                                                               if was[1].get(path) != now[1].get(path)])
                        assert case == "rejected" or any(path.endswith("/app") for path in now[1]), sorted(now[1])
                continue
            while found := difference(expected, seen):
                new = once_more(*found)
                seen = new.get(mode, seen)
                expected = kept_by[replay] = new.get(first[replay], expected)
        def runs():
            if case != "rejected":
                app, = (path for path in (work / "app/build/gti/dev").rglob("app") if path.is_file())
                assert subprocess.run([app]).returncode == 0
        runs()
    finally:
        for store in STORES:
            shutil.rmtree(store / namespace, ignore_errors=True)
    return repeats


# Resident libraries off here, on in macro_saved_outputs_resident.
for RESIDENT in (os.environ.get("GTI_TEST_RESIDENT", "off"),):
    assert RESIDENT in ("off", "on"), RESIDENT
    for case in sys.argv[2:]:
        repeats = run(case) or 0
        tell(f"case {case} repeats {repeats}")
        print(f"{case}: passed after {repeats} repeats", flush=True)
