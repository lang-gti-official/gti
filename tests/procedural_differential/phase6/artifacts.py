#!/usr/bin/env python3
"""Saved macro records must not change what a build writes or says (RFC 0020
Phase 6).

    artifacts.py GTI OUT [--only NAME,...] [--jobs J]
    artifacts.py --cover GTI OUT...

Each fixture is a macro module with a call. It is built in two shapes:
package, an app that depends on a gti-library whose own code expands the
macro (exported: the app expands the package's macro), and direct, one
gti command with the raw-pointer audit on. Every build starts with no build
directory at the same path, so files and messages can be compared exactly:

  off, off-again   nothing saved (off is the reference, off-again the control)
  interpreter      nothing saved, the interpreter (its own replay data, which
                   the package would keep, is off)
  cold             an empty namespace
  warm             everything saved: results are replayed
  libraries        libraries and proofs saved, no results: load and execute

Then one token of a call changes, and off-edited is compared with
warm-edited (a saved library, new input) and again-edited (its replay).
In the then- fixtures that change makes a build fail whose producer was
saved by the good build before.

A second project of the same sources emits its MIR instead (mir-off, cold,
warm, libraries, off-edited, warm-edited), which must be the same bytes: it
shows facts of the program that no build file has, such as the
native-object-layout mark.

A third project of the package shape keeps its build directory: it is built,
edited and built again, then edited back and built a third time, once with
nothing saved (kept-off-...) and once with saving on (kept-on-...), which
must give the same after each step. Only such builds may use a proof of the
project's own cache directory, and only they may hold the one file that
names that directory (LIFETIME, a random value). Any other build with that
file is a failure. Such a build must also save no proof for other projects:
after the first build, the only new files among the proofs may be the
project's own (project-<64 hex digits>).

--cover reads finished runs of one compiler: every fixture in both shapes
exactly once, all clean, and LIFETIME written by at least one build, for
otherwise its exemption tests nothing.

Compared: the exit code, everything the build prints except macro trace
lines, the program's result, and every file under build/. A file that
differs between off and off-again is not a function of the inputs, no other
comparison could cover it, and it is a failure: none is left out. The interpreter's checked-v1 record must be the native
one without exactly the linker's files (LINKER). The trace must
show that each mode did what its name says. Exit 1 on any failure."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import p6trace as T  # noqa: E402
import project as P  # noqa: E402
import table  # noqa: E402

APP = """manifest-version = 1
[package]
name = "app"
version = "1.0.0"
[dependencies]
lib = { path = "lib" }
[targets.app]
kind = "executable"
root = "src/main.gti"
"""
LIB = """manifest-version = 1
[package]
name = "lib"
version = "1.0.0"
[modules]
lib = "src/lib.gti"
[targets.lib]
kind = "gti-library"
root = "src/lib.gti"
library-profile = "package"
"""
SYNTAX = "export module lib.macro;\nimport std.syntax;\n"
SAME = """
export #macro(proc) std::syntax::expr same(std::syntax::tokens input) {
  return std::syntax::parse(std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64));
}
"""


def counted(before: str, body: str) -> str:
    """A macro that returns its argument after running body, which may
    declare or use anything in before; n is the number of tokens."""
    return SYNTAX + before + """
export #macro(proc) std::syntax::expr count(std::syntax::tokens input) {
  int n = int(std::syntax::size(input));
""" + body + """
  return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
"""


def literal(text: str) -> str:
    return f'std::syntax::parse(std::syntax::literal("{text}", std::syntax::location(input, 0u64, 1u64)))'


RESIDENTS = """
export constexpr int total(int n) { mut int t = 0; for (mut int i = 0; i < n; i++) { t += i; } return t; }
export constexpr int twice<T>(T v) { return 2 * int(sizeof(T)); }
export constexpr int inner<T>(T v) { constexpr int base = total(4); return base + int(sizeof(T)); }
"""
RESIDENT_USE = """  constexpr int a = total(4);
  constexpr int b = twice<int>(3);
  if (a + b + total(n) + inner<int>(1) == 0) return """ + literal("0") + ";"


def generic(name: str, own: int) -> str:
    """Constants the macro's producer evaluated too, and two that no macro
    did: those are saved in every build, under a key that names what is
    visible, and a warm build must find the same key (finding O-1)."""
    return (f"int {name}<T>(T v) {{ constexpr int a = total(4); constexpr int b = twice<int>(3); "
            f"constexpr int c = total({own}); constexpr int d = twice<int64_t>({own}i64); "
            "static_assert(total(4) == 6); return a + b + c + d + int(sizeof(T)); }\n")


# A generic helper whose layout query is of a class, which marks the program
# as needing the native object layout, around a constant ordinary code
# evaluates too.
LAID_OUT = RESIDENTS + """
export struct Pair<T> { T first; T second; constexpr Pair(T a, T b) : first(a), second(b) {} };
export constexpr int measured<T>(T v) { constexpr int base = total(4); return base + int(sizeof(Pair<T>)); }
"""


HELPERS = table.LIBRARY.replace("export module table;", "export module lib.macro;")
assert HELPERS != table.LIBRARY
COUNT = ("count!({42})", "count!({41 + 1})")


@dataclass
class Fixture:
    macro: str
    call: str = COUNT[0]
    edited: str = COUNT[1]
    builds: bool = True  # False: the build must fail, with the same messages
    exported: bool = False  # the app, not the package, expands the macro
    # The app holds the macro and the ordinary code beside it, and this
    # package source the constexpr functions both evaluate. O-1 shows only
    # here, in the app's record of evaluations of a package's functions, and
    # only when a constant sits in a generic helper of the macro (inner).
    shared: str = ""
    edited_builds: bool | None = None  # False: builds, is saved, and then the edit makes it fail
    before: str = ""  # ordinary code before and after the function with the call
    after: str = ""
    old: str = ""  # what the edit replaces, when that is not the call
    layout: bool = False  # the program's MIR must ask for the native object layout
    finding: str = ""  # a diagnostic the direct build must report, so the case is not empty

    def ok(self, mode: str) -> bool:
        return self.builds if self.edited_builds is None or not mode.endswith("edited") else self.edited_builds


# The verifier's list W1-W8 (what a request with a saved proof skips) is
# where these come from.
FIXTURES = {
    "one": Fixture(SYNTAX + SAME, "same!({42})", "same!({41 + 1})"),
    "helpers": Fixture(HELPERS, "shift!({a b c}) + ident!({1 + 1}) + shift!({a})",
                       "shift!({a b}) + ident!({1 + 1}) + shift!({a})"),
    "exported": Fixture(HELPERS, "shift!({a b c}) + ident!({1 + 1})", "shift!({a b}) + ident!({1 + 1})",
                        exported=True),
    # Warnings in bodies only the macro uses: plain, generic, class member.
    "warnings": Fixture(counted("""
constexpr int plain(int v) { mut int unused = 1; return v; int never = 2; }
constexpr T generic<T>(T v) { mut int unused = 1; return v; }
class Box { int v; public: constexpr Box(int x) : v(x) {} constexpr int get() { mut int unused = 1; return this.v; } };
""", "  if (plain(n) + generic(n) + Box(n).get() == 0) return " + literal("0") + ";")),
    # The macro's own body, and a helper body nothing demands.
    "own-warnings": Fixture(counted("constexpr int nobody(int v) { mut int unused = 1; return v; }\n",
                                    "  mut int unused = 1;")),
    # One unsafe access through a raw address, in a helper only the macro
    # uses: the audit reports it.
    "audit": Fixture(SYNTAX.replace("import", "import std.memory;\nimport", 1) + """
class Cell {
  mut int v = 1;
public:
  constexpr Cell() {}
  constexpr void bump() mut { this.v += 1; }
  constexpr int& get() { return this.v; }
};
constexpr int through(int n) {
  mut Cell c{};
  const int* first = &c.get();
  c.bump();
  unsafe {
    int& r = std::assume_ref(first, c);
    return r + n;
  }
}
""" + counted("", "  if (through(n) == 0) return " + literal("0") + ";").removeprefix(SYNTAX), finding="GTI-S2102"),
    # A class and a layout only the macro instantiates, with assertions
    # that hold.
    "assertions": Fixture(counted("""
class Checked<T> {
  static_assert(sizeof(T) == 4u64, "four bytes");
  T v;
public:
  constexpr Checked(T x) : v(x) {}
  constexpr T get() { return this.v; }
};
constexpr T sized<T>(T v) { static_assert(alignof(T) == 4u64); return v; }
""", "  if (Checked<int>(n).get() + sized<int>(n) == 0) return " + literal("0") + ";")),
    # The same assertions, one failing, in a branch this input does not take.
    "class-assertion-fails": Fixture(counted("""
class Checked<T> {
  static_assert(sizeof(T) == 4u64, "four bytes");
  T v;
public:
  constexpr Checked(T x) : v(x) {}
  constexpr T get() { return this.v; }
};
""", "  if (n > 100) { auto c = Checked<int64_t>(1i64); if (c.get() == 0i64) return " + literal("0") + "; }"),
                                     builds=False),
    "layout-assertion-fails": Fixture(counted(
        'constexpr T sized<T>(T v) { static_assert(alignof(T) == 4u64, "aligned to four"); return v; }\n',
        "  if (n > 100 && sized<int64_t>(1i64) == 0i64) return " + literal("0") + ";"), builds=False),
    "helper-error": Fixture(counted('constexpr int wrong(int v) { bool b = "text"; return v; }\n',
                                    "  if (n > 100 && wrong(n) == 0) return " + literal("0") + ";"), builds=False),
    # Unused by the macro: reported by the ordinary pass, beside a good one.
    "other-error": Fixture(counted('int wrong(int v) { bool b = "text"; return v; }\n', ""), builds=False),
    # The macro runs, and its result does not fit the caller.
    "caller-error": Fixture(SYNTAX + SAME, "same!({true}).nothing", "same!({false}).nothing", builds=False),
    "macro-fails": Fixture(counted("", '  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "refused");'),
                           builds=False),
    # Ordinary code evaluates the constant calls the macro's producer
    # evaluates too, before and after the macro call: in plain functions,
    # and in the bodies of generic ones, which are analysed per instance.
    "resident": Fixture(counted(RESIDENTS, RESIDENT_USE), "early() + count!({42}) + late()",
                        "early() + count!({41 + 1}) + late()",
                        before="int early() { constexpr int a = total(4); constexpr int b = twice<int>(3); return a + b; }\n",
                        after="int late() { constexpr int a = total(4); constexpr int b = twice<int>(3); return a * b; }\n"),
    "reanalysis": Fixture(counted(RESIDENTS, RESIDENT_USE),
                          "early<int>(1) + count!({42}) + late<int>(1) + late<int64_t>(1i64)",
                          "early<int>(1) + count!({41 + 1}) + late<int>(1) + late<int64_t>(1i64)",
                          before=generic("early", 5), after=generic("late", 6)),
    "reanalysis-app": Fixture(counted(RESIDENTS, RESIDENT_USE),
                              "early<int>(1) + count!({42}) + late<int>(1) + late<int64_t>(1i64)",
                              "early<int>(1) + count!({41 + 1}) + late<int>(1) + late<int64_t>(1i64)",
                              before=generic("early", 5), after=generic("late", 6), shared=RESIDENTS),
    # Only the macro asks for the layout; the app shares its constant.
    "layout": Fixture(counted(LAID_OUT, "  if (measured<int>(1) + total(n) == 0) return " + literal("0") + ";"),
                      "early<int>(1) + count!({42}) + late<int>(1)", "early<int>(1) + count!({41 + 1}) + late<int>(1)",
                      before=generic("early", 5), after=generic("late", 6), layout=True),
    "layout-app": Fixture(counted(LAID_OUT, "  if (measured<int>(1) + total(n) == 0) return " + literal("0") + ";"),
                          "early<int>(1) + count!({42}) + late<int>(1)",
                          "early<int>(1) + count!({41 + 1}) + late<int>(1)",
                          before=generic("early", 5), after=generic("late", 6), shared=LAID_OUT, layout=True),
    # The first call succeeds and its producer is saved; then a new input
    # makes the macro refuse, or divide by zero, or the caller stops
    # accepting the result, or an unrelated function in the module is wrong.
    "then-refuses": Fixture(counted("", '  if (n > 3) return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "refused");'),
                            edited_builds=False),
    "then-divides": Fixture(counted("constexpr int ratio(int v) { return 100 / (v - 5); }\n",
                                    "  if (ratio(n) == 0) return " + literal("0") + ";"), edited_builds=False),
    "then-caller": Fixture(SYNTAX + SAME, "same!({42})", "same!({true}).nothing", edited_builds=False),
    "then-module": Fixture(counted("int other(int v) { return v; }\n", ""), old="int other(int v) { return v; }",
                           edited='int other(int v) { bool b = "text"; return v; }', edited_builds=False),
    # Reads below build/ draw a warning of their own.
    "reads-build": Fixture(SYNTAX.replace("import", "import std.macro;\nimport", 1) + """
export #macro(proc) std::syntax::expr count(std::syntax::tokens input) {
  auto file = std::macro::caller().read("build/gti/none.txt");
  if (file) return std::syntax::fail(std::syntax::location(input, 0u64, 1u64), "found");
  return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
"""),
}
SHAPES = ("package", "direct")
CACHE = "gti/cache/"


def files(fixture: str, shape: str) -> dict[str, str]:
    f = FIXTURES[fixture]
    if shape == "direct":
        return {"macro.gti": f.macro, "main.gti": 'import "macro.gti";\nimport std.io;\n' + f.before
                + f"int main() {{ std::println({f.call}); return 0; }}\n" + f.after}
    if f.shared:
        return {"gti.toml": APP, "lib/gti.toml": LIB, "lib/src/lib.gti": "export module lib;\n" + f.shared,
                "src/macro.gti": f.macro.replace("lib.macro", "app.macro").replace(f.shared, "").replace(
                    "import std.syntax;", "import std.syntax;\nimport lib;"),
                "src/main.gti": 'import lib;\nimport "macro.gti";\nimport std.io;\n'
                                + f.before +
                                f"int main() {{ std::println({f.call}); return 0; }}\n" + f.after}
    answer = f"export namespace l {{ int answer() {{ return {f.call}; }} }}\n"
    lib, more = {"lib/src/macro.gti": f.macro,
                 "lib/src/lib.gti": 'export module lib;\nimport "macro.gti";\n\n' + f.before + answer + f.after}, ""
    if f.exported:  # the public module holds the macros, and only the app expands them
        lib = {"lib/src/lib.gti": f.macro.replace("export module lib.macro;", "export module lib;") + "\n" + "export namespace l { int answer() { return 5; } }\n"}
        more = f" std::println({f.call});"
    return {"gti.toml": APP, "lib/gti.toml": LIB, **lib,
            "src/main.gti": "import lib;\nimport std.io;\n"
                            f"int main() {{ std::println(l::answer());{more} return 0; }}\n"}


# The files a checked-v1 record lists because the build linked a macro
# library. The interpreter links none, so its record must be the native one
# without exactly these lines. Fixed paths: another toolchain is a failure.
TOOLS = "/Library/Developer/CommandLineTools/"
LINKER = {"darwin": (TOOLS + "SDKs/MacOSX.sdk/usr/lib/libSystem.tbd", TOOLS + "usr/bin/ld",
                     TOOLS + "usr/lib/libcodedirectory.dylib", TOOLS + "usr/lib/libtapi.dylib"),
          "linux": ("/usr/bin/ld",)}


def without_linker(record: bytes, linker: tuple[str, ...]) -> bytes | None:
    """The record without the linker's lines, or None if it does not list
    each of them exactly once."""
    rest, seen = [], []
    for line in record.split(b"\n"):
        m = re.fullmatch(rb"\d+ \d+ \d+ \d+ \d+ (/.*)", line)
        if m and os.fsdecode(m[1]) in linker:
            seen.append(os.fsdecode(m[1]))
        else:
            rest.append(line)
    return b"\n".join(rest) if sorted(seen) == sorted(linker) else None


def interpreter_record(native: bytes, got: bytes, linker: tuple[str, ...]) -> str:
    """What is wrong with the interpreter's checked-v1 record, or nothing."""
    want = without_linker(native, linker)
    if want is None:
        return f"the native record does not list each linker file once: {', '.join(linker)}"
    if want != got:
        return "not the native record without its linker files: " + unlike(
            os.fsdecode(got).split("\n"), os.fsdecode(want).split("\n"))
    return ""


def outputs(build: Path, records: dict[str, bytes] | None = None) -> dict[str, str]:
    """Every file by path. A checked-v1 record lists the files it read with
    size, two times and inode; for a file this build itself wrote (the
    .gtilib) the times and inode are new in every build and are left out."""
    own = re.compile(rb"(?m)^(\d+ \d+) \d+ \d+ \d+ (?=" + re.escape(os.fsencode(build)) + rb"/)")
    found = {}
    for p in sorted(build.rglob("*")):
        if p.is_file():
            data = p.read_bytes()
            if p.parent.name == "checked-v1":
                data = own.sub(rb"\1 ", data)
                if records is not None:
                    records[str(p.relative_to(build))] = data
            found[str(p.relative_to(build))] = hashlib.sha256(data).hexdigest()
    return found


# The file with the random name of a cache directory. It is written when the
# first proof is saved for that directory, so never in a clean build or with
# saving off.
LIFETIME = "macro-lifetime-v1"


def lifetime(mode: str, files: dict[str, str], size: int | None = 32) -> tuple[set[str], list[str]]:
    """What to leave out of the comparison of this build, and what is wrong."""
    path = CACHE + LIFETIME
    if path not in files:
        return set(), []
    if mode in ("kept-on-edited", "kept-on-back"):
        return {path}, [] if size == 32 else [f"{mode}: {path} has {size} bytes, not 32"]
    return set(), [f"{mode}: has {path}"]


def compare(want: dict[str, str], got: dict[str, str], volatile: set[str]) -> list[str]:
    """Paths that are in one build only, or in both with other bytes."""
    return sorted(p for p in want.keys() | got.keys() if p not in volatile and want.get(p) != got.get(p))


def messages(log: str) -> list[str]:
    """Everything printed except the macro trace."""
    return [l for l in log.splitlines() if not re.match(r"(macro|project)-[a-z-]+ ", l)]


def expected(mode: str, c: dict[str, int], builds: bool) -> bool:
    """Did the build do what its mode says? A build that must fail may stop
    before any macro runs, so then only the absence of storage is checked."""
    n = c["requests"]
    if mode.startswith("interpreter"):
        return c["executed"] == c["loaded"] == c["replayed"] == 0 and (c["interpreted"] > 0 or not builds)
    if mode.startswith("off"):
        return c["replayed"] == c["published"] == 0 and (c["compiled"] > 0 or not builds)
    if not builds:
        return True
    if mode == "cold":
        return c["compiled"] > 0 and c["published"] > 0
    if mode == "warm":
        return n > 0 and c["replayed"] == n and c["compiled"] == c["staged"] == c["executed"] == 0
    if mode == "again-edited":
        return n > 0 and c["replayed"] == n
    # A new input may need a proof of its own, but no compilation.
    return c["compiled"] == 0 and c["loaded"] > 0 and c["executed"] > 0 and (mode != "libraries" or c["staged"] == 0)


def unlike(got, want) -> str:
    """The lines that are in one of two message lists only, or both values."""
    if isinstance(got, list) and isinstance(want, list):
        return f"only here {[x for x in got if x not in want]}, only there {[x for x in want if x not in got]}, " \
               f"{len(got)} and {len(want)} lines"
    return f"{got} instead of {want}"


def judge_mir(mir: dict[str, dict], f: Fixture) -> list[str]:
    """What is wrong with the emitted MIR of one fixture, by mode."""
    problems = []
    for mode, b in mir.items():
        want, builds, plain = mir[MIR[mode]], f.ok(mode), mode.removeprefix("mir-")
        if (b["rc"] == 0) != builds or bool(b["mir"]) != builds:
            problems.append(f"{mode}: exit code {b['rc']}, {len(b['mir'] or '')} bytes of MIR")
        if not expected(plain, b["counts"], builds):
            problems.append(f"{mode}: did not do what its name says: {b['counts']}")
        for what in ("rc", "messages"):
            if b[what] != want[what]:
                problems.append(f"{mode}: {what} not as {MIR[mode]}: {unlike(b[what], want[what])}")
        if b["mir"] != want["mir"]:
            problems.append(f"{mode}: the MIR is not {MIR[mode]}'s: "
                            f"{unlike((b['mir'] or '').splitlines(), (want['mir'] or '').splitlines())[:600]}")
    if f.layout and not has_layout(mir["mir-off"]):
        problems.append(f"mir-off: no {LAYOUT} line: the case shows nothing")
    return problems


def has_layout(b: dict) -> bool:
    return LAYOUT in (b["mir"] or "").splitlines()


def proofs(ns: str) -> dict[str, list[str]]:
    """The names of the saved proofs: for every project, and this one's own."""
    names = sorted(p.name for p in (Path.home() / ".gti-macro-producers-v1" / ns).glob("*") if p.name != P.USAGE)
    own = [n for n in names if re.fullmatch(r"project-[0-9a-f]{64}", n)]
    return {"shared": [n for n in names if n not in own], "own": own}


def judge_kept(kept: dict[str, dict], f: Fixture) -> list[str]:
    """What is wrong with the builds over an earlier build directory."""
    problems = []
    for mode, b in kept.items():
        builds, out, wrong = f.ok(mode), *lifetime(mode, b["files"], b["sizes"].get(CACHE + LIFETIME))
        problems += wrong
        if (b["rc"] == 0) != builds:
            problems.append(f"{mode}: exit code {b['rc']}")
        c = b["counts"]
        if mode.startswith("kept-off"):
            if c["replayed"] or c["published"]:
                problems.append(f"{mode}: saved records with saving off: {c}")
            continue
        if mode == "kept-on-first" and not expected("cold", c, builds) or mode == "kept-on-back" and c["compiled"]:
            problems.append(f"{mode}: did not do what its name says: {c}")
        if mode == "kept-on-first" and b["proofs"]["own"]:
            problems.append(f"{mode}: a clean build saved a proof of the project's own: {b['proofs']['own']}")
        if new := sorted(set(b["proofs"]["shared"]) - set(kept["kept-on-first"]["proofs"]["shared"])):
            problems.append(f"{mode}: saved proofs for every project: {new}")
        ref = mode.replace("-on-", "-off-")
        want = kept[ref]
        for what in ("rc", "messages", "program"):
            if b[what] != want[what]:
                problems.append(f"{mode}: {what} not as {ref}: {unlike(b[what], want[what])}")
        if bad := compare(want["files"], b["files"], out):
            problems.append(f"{mode}: files differ from {ref}: " + ", ".join(
                f"{p} ({b['sizes'].get(p)} bytes, not {want['sizes'].get(p)})" for p in bad[:6]) + f"; {len(bad)} in all")
    return problems


def judge(built: dict[str, dict], shape: str, f: Fixture) -> tuple[list[str], list[str]]:
    """(problems, volatile files) of one fixture's builds, by mode."""
    problems = []
    volatile = set(compare(built["off"]["files"], built["off-again"]["files"], set()))
    for p in sorted(volatile):  # and then no other comparison covers it
        problems.append(f"{p} differs between two builds with nothing saved")
    if f.finding and shape == "direct" and not any(f.finding in l for l in built["off"]["messages"]):
        problems.append(f"no {f.finding} reported: the case shows nothing")
    for mode, b in built.items():
        builds = f.ok(mode)
        problems += lifetime(mode, b["files"])[1]
        if (b["rc"] == 0) != builds:
            problems.append(f"{mode}: exit code {b['rc']}")
        if not expected(mode, b["counts"], builds):
            problems.append(f"{mode}: did not do what its name says: {b['counts']}")
        if builds and shape == "package" and sum(p.endswith(".gtilib") for p in b["files"]) != 1:
            problems.append(f"{mode}: not exactly one .gtilib")
        ref = REFERENCE[mode]
        want = built[ref]
        for what in ("rc", "messages", "program"):
            if b[what] != want[what]:
                problems.append(f"{mode}: {what} not as {ref}: {unlike(b[what], want[what])}")
        if builds and shape == "package" and b["rows"] != ([ROW[mode]] if ROW[mode] else []):
            problems.append(f"{mode}: package expansion rows {b['rows']}, not {[ROW[mode]] if ROW[mode] else []}")
        if mode in ENGINE_PAIRS:
            problems += engine_compare(mode, b, ref, want)
            continue
        bad = compare(want["files"], b["files"], volatile)
        products = [p for p in bad if not p.startswith(CACHE)]
        for p in products:
            problems.append(f"{mode}: {p} is not the file {ref} wrote: "
                            f"{b['sizes'].get(p)} bytes, not {want['sizes'].get(p)}")
        if len(bad) > len(products):
            kinds = Counter(p.split("/")[2] for p in bad if p.startswith(CACHE))
            problems.append(f"{mode}: build cache files differ from {ref}: {dict(kinds)}")
    return problems, sorted(volatile)


# Each mode's reference. Phase 7 (NOTE P7-ARTIFACTS): a build with replay on writes one package row of
# expansions named for its engine (package-expansions-v2:aot or :interpreter), one with replay off none.
# So the interpreter (replay off) is compared with native with replay off, file for file; and each
# engine's replay-on build with its replay-off build, which it may differ from only by that one row.
# The finished program is byte-equal across all of them.
REFERENCE = {"off": "off", "off-again": "off", "off-noreplay": "off", "interpreter": "off-noreplay",
             "interpreter-replay": "interpreter", "cold": "off", "warm": "off", "libraries": "off"}
# Compared with engine_compare, not file for file: another engine, or the same with replay on or off.
ENGINE_PAIRS = ("off-noreplay", "interpreter", "interpreter-replay")
# The engine whose expansion row each mode's .gtilib carries (exactly one), or None for no row.
ROW = {"off": "aot", "off-again": "aot", "off-noreplay": None, "interpreter": None,
       "interpreter-replay": "interpreter", "cold": "aot", "warm": "aot", "libraries": "aot"}
# The emitted MIR, from builds of its own in a namespace of its own.
MIR = {"mir-off": "mir-off", "mir-cold": "mir-off", "mir-warm": "mir-off", "mir-libraries": "mir-off",
       "mir-off-edited": "mir-off-edited", "mir-warm-edited": "mir-off-edited"}
LAYOUT = "native-object-layout"  # the MIR's line for SemanticModel::nativeObjectLayout_
REFERENCE.update({"off-edited": "off-edited", "warm-edited": "off-edited", "again-edited": "off-edited"})
ROW.update({"off-edited": "aot", "warm-edited": "aot", "again-edited": "aot"})


def build(pr: P.Project, shape: str, *flags: str, keep: bool = False, **env) -> tuple[int, str]:
    """One build into a new build/; an earlier one is set beside it, or kept."""
    b = pr.where / "build"
    if b.exists() and not keep:
        b.rename(pr.where / f"build-{len(list(pr.where.glob('build-*')))}")
    common = ["--progress=never", "--color=never"]
    cmd = ["build", "--offline", *common]
    if shape == "direct":
        b.mkdir()
        cmd = ["main.gti", "--raw-pointer-audit=warn", "--error-limit", "0", *common, "-o", "build/app"]
    p = subprocess.run([str(pr.gti), *cmd, *flags], cwd=pr.where, env=pr.env(**env), stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, timeout=300)
    return p.returncode, p.stdout


# Phase 7 (NOTE P7-ARTIFACTS): what one engine's build may differ in from another's, or from its own
# build with replay off. An identity is a 64-hex digest: the engine and the replay setting are part of
# the identities of the package, its embedded object's symbols, records-v1 and the cache's file names.
HEX = re.compile(rb"[0-9a-f]{64}")
ROW_TEXT = re.compile(rb"(\d+):package-expansions-v2:([a-z]+)(\d+):")


def strip_rows(body: bytes) -> tuple[bytes, list[str], int]:
    """The package body without its expansion rows, the rows' engines, and the bytes removed."""
    rows, removed = [], 0
    while m := ROW_TEXT.search(body):
        if int(m[1]) != len(b"package-expansions-v2:" + m[2]):
            return body, rows + ["malformed"], removed
        end = m.end() + int(m[3])
        removed += end - m.start()
        body, rows = body[:m.start()] + body[end:], rows + [m[2].decode()]
    return body, rows, removed


# The only two identities of a package that differ by engine or replay setting; every other byte,
# its 13 other identities included, must be equal once the expansion row is taken out:
# - header field IDENTITY_FIELD, the library compatibility identity: it includes the macro engine
#   (driver/build.cpp, identity.add("macro-engine", ...)), so it differs by engine, not by replay;
# - the last 64 bytes, the bundle's own checksum, sha256 of everything before it
#   (driver/library_bundle.cpp, result += digest(result)): it differs with any byte, the row
#   included. It is checked against the bytes, not masked, and then left out.
IDENTITY_FIELD = 2


def library_facts(data: bytes) -> tuple[bytes, list[str], int]:
    """A .gtilib without its rows, its checksum and its compatibility identity; its rows (with
    "unreadable" or "bad checksum" when it is not a sound package); the row bytes removed."""
    if len(data) < 80 or hashlib.sha256(data[:-64]).hexdigest().encode() != data[-64:]:
        return data, ["bad checksum"], 0
    data = data[:-64]
    o, fields = 16, []
    while o + 4 <= len(data):
        n = int.from_bytes(data[o:o + 4], "little")
        fields.append(data[o + 4:o + 4 + n])
        o += 4 + n
        if fields[-1].startswith(b"gti.package"):
            break
    else:
        return data, ["unreadable"], 0
    if len(fields) <= IDENTITY_FIELD + 1 or not HEX.fullmatch(fields[IDENTITY_FIELD]):
        return data, ["unreadable"], 0
    fields[IDENTITY_FIELD] = b"#" * 64
    body, rows, removed = strip_rows(fields[-1])
    return data[:16] + b"".join(fields[:-1]) + body + data[o:], rows, removed


def engine_facts(build: Path, got: dict[str, str]) -> dict:
    """Per kind (a cache directory, or a path with its identities masked), the digests of every file
    but checked-v1 with rows taken out and identities masked; the package's rows and sizes."""
    norm, rows, size, stripped = {}, [], None, None
    for rel in got:
        if rel.startswith(CACHE + "checked-v1/"):
            continue
        data = (build / rel).read_bytes()
        if rel.endswith(".gtilib"):
            data, rows, removed = library_facts(data)
            size = (build / rel).stat().st_size
            stripped = size - removed
        else:
            data = HEX.sub(b"#" * 64, data)
        kind = rel.split("/")[2] if rel.startswith(CACHE) else HEX.sub(b"#", os.fsencode(rel)).decode()
        norm.setdefault(kind, []).append(hashlib.sha256(data).hexdigest())
    return {"norm": {k: sorted(v) for k, v in norm.items()}, "rows": rows, "lib_size": size, "lib_stripped": stripped}


def checked_record(record: bytes, b: dict) -> tuple[bytes, str]:
    """A checked-v1 record with identities masked and its own package's size as without rows.
    The size it names must be the package's real size."""
    def own(m: re.Match) -> bytes:
        return m[1] + (str(b["lib_stripped"]).encode() if int(m[2]) == b["lib_size"] else b"WRONG-SIZE") + m[3]
    out = re.sub(rb"(?m)^(\d+ )(\d+)( /\S*\.gtilib)$", own, HEX.sub(b"#" * 64, record))
    return out, "" if b"WRONG-SIZE" not in out else "names its own package with another size"


def engine_compare(mode: str, b: dict, ref: str, want: dict) -> list[str]:
    """Across engines and across replay: the finished program byte for byte, and every other file
    equal once rows are taken out and identities masked; the native checked-v1 record less its
    linker files where the engines differ."""
    problems = []
    if b["app"] != want["app"]:
        problems.append(f"{mode}: the finished program is not {ref}'s, byte for byte")
    for kind in sorted(b["norm"].keys() | want["norm"].keys()):
        x, y = b["norm"].get(kind, []), want["norm"].get(kind, [])
        if x != y:
            problems.append(f"{mode}: {kind}: {len(x)} files, {len(y)} in {ref}; "
                            f"{len(set(x) - set(y))} differ in more than identities and rows")
    mine, theirs = sorted(b["records"]), sorted(want["records"])
    if len(mine) != len(theirs):
        problems.append(f"{mode}: {len(mine)} checked-v1 records, {len(theirs)} in {ref}")
    for p, q in zip(mine, theirs):
        got, why = checked_record(b["records"][p], b)
        ref_record, why_ref = checked_record(want["records"][q], want)
        problems += [f"{mode}: {p}: {w}" for w in (why, why_ref) if w]
        if mode.startswith("interpreter") != ref.startswith("interpreter"):
            wrong = interpreter_record(ref_record, got, LINKER[sys.platform])
        else:
            wrong = "" if got == ref_record else "differs in more than identities and its package's rows: " + unlike(
                os.fsdecode(got).split("\n"), os.fsdecode(ref_record).split("\n"))
        if wrong:
            problems.append(f"{mode}: {p}: {wrong}")
    return problems


def result(where: Path, rc: int, log: str) -> dict:
    """All that a build under where left and printed, and its program's result."""
    records = {}
    got = outputs(where / "build", records)
    apps = [p for p in got if p.endswith("/app") or p == "app"]
    program = None
    if rc == 0:
        q = subprocess.run([str(where / "build" / apps[0])], capture_output=True, text=True, timeout=30)
        program = [q.returncode, q.stdout]
    return {"rc": rc, "messages": messages(log), "files": got, "records": records, "counts": T.counts(log), "program": program,
            "app": {p: got[p] for p in apps}, **engine_facts(where / "build", got),
            "sizes": {p: (where / "build" / p).stat().st_size for p in got}}


def run_kept(gti: Path, out: Path, fixture: str) -> dict[str, dict]:
    """The builds over an earlier build directory. Both lines of builds see
    the same source files, and each finds its own directory as build/."""
    f, where = FIXTURES[fixture], out / fixture / "package-kept"
    fs = files(fixture, "package")
    for name in fs:
        (where / name).parent.mkdir(parents=True, exist_ok=True)
    ns = P.new_namespace(f"artifacts-{fixture}-kept")
    pr, built = P.Project(gti, where, fs, ns), {}
    for state in ("first", "edited", "back"):
        if state != "first":
            for name, text in fs.items():
                pr.write(name, text.replace(f.old or f.call, f.edited) if state == "edited" else text)
        for saving in ("off", "on"):
            mode, own = f"kept-{saving}-{state}", where / f"build-{saving}"
            if own.exists():
                own.rename(where / "build")
            env = {"GTI_PACKAGE_CACHE": str(where / f"packages-{saving}")}
            if saving == "off":
                env["GTI_MACRO_DISABLE_CACHE"] = "1"
            rc, log = build(pr, "package", keep=True, **env)
            (where / f"{mode}.log").write_text(log)
            built[mode] = {**result(where, rc, log), "proofs": proofs(ns)}
            if (where / "build").exists():  # a build may fail before it makes one
                (where / "build").rename(own)
    return built


def run(gti: Path, out: Path, fixture: str, shape: str) -> dict[str, dict]:
    f, where = FIXTURES[fixture], out / fixture / shape
    fs = files(fixture, shape)
    for name in fs:
        (where / name).parent.mkdir(parents=True, exist_ok=True)
    ns = P.new_namespace(f"artifacts-{fixture}-{shape}")
    pr, built = P.Project(gti, where, fs, ns), {}
    for mode in REFERENCE:
        if mode == "libraries":
            P.drop_expansions(ns)
        if mode == "off-edited":
            for name in fs:
                pr.write(name, pr.read(name).replace(f.old or f.call, f.edited))
        env = {"GTI_PACKAGE_CACHE": str(where / f"packages-{mode}")}
        if mode.startswith("off") or mode.startswith("interpreter"):
            env["GTI_MACRO_DISABLE_CACHE"] = "1"
        if mode.startswith("interpreter"):
            env["GTI_MACRO_ENGINE"] = "interpreter"
        if mode in ("interpreter", "off-noreplay"):
            env["GTI_MACRO_DISABLE_REPLAY"] = "1"
        rc, log = build(pr, shape, **env)
        (where / f"{mode}.log").write_text(log)
        if "GTI_MACRO_DISABLE_CACHE" not in env:
            P.require_storage(log, ns)
        built[mode] = result(where, rc, log)
    return built


def run_mir(gti: Path, out: Path, fixture: str, shape: str) -> dict[str, dict]:
    f, where = FIXTURES[fixture], out / fixture / f"{shape}-mir"
    fs = files(fixture, shape)
    for name in fs:
        (where / name).parent.mkdir(parents=True, exist_ok=True)
    ns = P.new_namespace(f"artifacts-{fixture}-{shape}-mir")
    pr, built = P.Project(gti, where, fs, ns), {}
    for mode in MIR:
        if mode == "mir-libraries":
            P.drop_expansions(ns)
        if mode == "mir-off-edited":
            for name in fs:
                pr.write(name, pr.read(name).replace(f.old or f.call, f.edited))
        env = {"GTI_PACKAGE_CACHE": str(where / f"packages-{mode}")}
        if mode.startswith("mir-off"):
            env["GTI_MACRO_DISABLE_CACHE"] = "1"
        rc, log = build(pr, shape, "--emit-mir", **env)
        (where / f"{mode}.log").write_text(log)
        if "GTI_MACRO_DISABLE_CACHE" not in env:
            P.require_storage(log, ns)
        written = [p for p in (where / "build").rglob("*") if p.name == "app.mir" or p == where / "build/app"]
        assert len(written) <= 1, written
        built[mode] = {"rc": rc, "messages": messages(log), "counts": T.counts(log),
                       "mir": written[0].read_text() if written else None}
    return built


def cover(gti: Path, outs: list[Path]) -> list[str]:
    """What keeps these runs from being one whole clean run."""
    problems, seen, named = [], Counter(), 0
    for o in outs:
        r = json.loads((o / "report.json").read_text())
        if r["gti_sha256"] != P.sha(gti):
            problems.append(f"{o}: another compiler")
        if r["default_changed"] or r["not_moved"]:
            problems.append(f"{o}: a namespace is not as it must be")
        for name, f in r["fixtures"].items():
            seen[name] += 1
            named += sum(CACHE + LIFETIME in b["files"] for b in f["kept"].values())
            if f["problems"]:
                problems.append(f"{name}: {len(f['problems'])} problems")
    want = Counter(f"{f} {shape}" for f in FIXTURES for shape in SHAPES)
    if seen != want:
        problems.append(f"missing {sorted((want - seen).elements())}, too many {sorted((seen - want).elements())}")
    if not named:
        problems.append(f"no build wrote {CACHE + LIFETIME}: its exemption tests nothing")
    return problems


def main() -> int:
    if sys.argv[1:2] == ["--cover"]:
        problems = cover(Path(sys.argv[2]).resolve(), [Path(o) for o in sys.argv[3:]])
        for x in problems:
            print(x)
        print(f"artifacts: {len(FIXTURES)} fixtures in {len(sys.argv) - 3} runs, {'BLOCKS' if problems else 'whole and clean'}")
        return 1 if problems else 0
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("gti", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--only", default=",".join(FIXTURES))
    ap.add_argument("--jobs", type=int, default=1)
    a = ap.parse_args()
    gti, out = a.gti.resolve(), a.out.resolve()
    out.mkdir(parents=True)  # refuses an earlier run's directory
    watch, report, bad = P.Watch(), {}, 0
    items = [(f, shape) for f in a.only.split(",") for shape in SHAPES]

    def one(item):
        try:
            return run(gti, out, *item), run_mir(gti, out, *item), run_kept(gti, out, item[0]) if item[1] == "package" else {}
        finally:
            P.retire_mine()

    try:
        with ThreadPoolExecutor(a.jobs) as ex:
            for (fixture, shape), (built, mir, kept) in zip(items, ex.map(one, items)):
                problems, volatile = judge(built, shape, FIXTURES[fixture])
                problems += judge_mir(mir, FIXTURES[fixture]) + judge_kept(kept, FIXTURES[fixture])
                bad += bool(problems)
                for b in [*built.values(), *kept.values()]:
                    del b["records"]
                layout = has_layout(mir["mir-off"])
                for b in mir.values():
                    b["mir"] = hashlib.sha256((b["mir"] or "").encode()).hexdigest()
                report[f"{fixture} {shape}"] = {"problems": problems, "volatile": volatile, "built": built,
                                                  "mir": mir, "kept": kept, LAYOUT: layout}
                print(f"{'FAIL' if problems else 'PASS'} {fixture} {shape}: {len(built)} builds, "
                      f"{len(built['off']['files'])} files, {len(built['off']['messages'])} lines; "
                      f"left out: {volatile or 'none'}; {len(kept)} over an earlier one; {len(mir)} of MIR, {'with' if layout else 'without'} {LAYOUT}",
                      flush=True)
                for x in problems:
                    print(f"     {x}")
    finally:
        w = watch.finish()
        (out / "report.json").write_text(json.dumps({"gti_sha256": P.sha(gti), "fixtures": report, **w}, indent=1))
    if w["default_changed"] or w["not_moved"]:
        bad += 1
    print(f"artifacts: {len(report)} projects, {'BLOCKS' if bad else 'clean'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
