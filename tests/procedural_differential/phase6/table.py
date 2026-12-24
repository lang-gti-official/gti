#!/usr/bin/env python3
"""RFC 0020 Phase 6 exit table as counted tests (goal-combined B1).

    table.py GTI WORKDIR [--rows 1,2,...] [--json OUT] [--other-gti GTI2]

Each row compiles a small user-defined fixture in fresh compiler processes
against a private namespace and checks the counts the trace reports:
staged, compiled, linked, loaded, executed, replayed. Outcomes (compile rc,
diagnostics, program exit code and output) must equal a run with persistent
caching disabled. Exit 1 if any row fails; every row prints PASS/FAIL with
its counts.

Rows (rfc-0020-copy.md lines 504-523, plus the coordinator's row 8):
 1 new process, changed tokens       load the library, execute, no compile, no full staging
 2 unchanged invocation              replay only: 0 staged/compiled/linked/loaded/executed
 3 theme read during expansion       rerun the affected expansion with the same library and no
                                     compilation; staged counts are reported per producer (ruling O3)
 4 helper body / baked constant      reject the old producer, rebuild (new key)
 5 incompatible or foreign record    refused before loading (state=invalid, the bad image never
                                     loaded), rebuilt; a namespace filled by another
                                     compiler build gives no hit
 6 damaged, swapped, truncated;      never load bad bytes; keep the previous generation
   interrupted publication
 7 caching disabled                  GTI_MACRO_DISABLE_CACHE and --no-cache: no persistent reads/writes;
                                     the interpreter leaves the namespace untouched and makes no
                                     storage access (counted); GTI_NATIVE_MACROS and
                                     GTI_NATIVE_MACRO_TRACE stop the compiler first (Phase 7)
 8 concurrent writers                two cold processes at once both succeed, one valid
                                     generation, no partial files; a third replays
 9 an edit that only moves a line    a warm run reports the new "Evaluation stopped here" position"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import secrets
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import isolation_warm as IW  # noqa: E402
import project as P  # noqa: E402

LIBRARY = """export module table;
import std.macro;
import std.string_view;
import std.syntax;

constexpr int BASE = 40;
// std::to_string is not constexpr: one digit is enough to see a change.
constexpr std::string_view digit(int value) {
  int v = value % 10;
  if (v == 0) return "0";
  if (v == 1) return "1";
  if (v == 2) return "2";
  if (v == 3) return "3";
  if (v == 4) return "4";
  if (v == 5) return "5";
  if (v == 6) return "6";
  if (v == 7) return "7";
  if (v == 8) return "8";
  return "9";
}

constexpr int scale(int v) { return v + BASE; }

export #macro(proc) std::syntax::expr shift(std::syntax::tokens input) {
  auto at = std::syntax::location(input, 0u64, 1u64);
  auto n = std::syntax::size(input);
  return std::syntax::parse(std::syntax::literal(digit(scale(int(n))), at));
}

export #macro(proc) std::syntax::expr ident(std::syntax::tokens input) {
  return std::syntax::parse(std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64));
}

export #macro(proc) std::syntax::expr theme(std::syntax::tokens input) {
  auto at = std::syntax::location(input, 0u64, 1u64);
  auto file = std::macro::caller().read("theme.txt");
  if (!file) return std::syntax::fail(at, "missing theme");
  if (file->contents() == "red") return std::syntax::parse(std::syntax::literal("2", at));
  return std::syntax::parse(std::syntax::literal("3", at));
}
"""
MAIN = """import "library.gti";
import std.io;
int main() {
  std::println(shift!({a b c}) + ident!({1 + 1}) + theme!({}));
  return 0;
}
"""
FILES = {"library.gti": LIBRARY, "main.gti": MAIN, "theme.txt": "red"}


MANIFEST = """manifest-version = 1
[package]
name = "table"
version = "1.0.0"

[targets.app]
kind = "executable"
root = "main.gti"
"""


class Row:
    def __init__(self, n: int, title: str):
        self.n, self.title, self.problems, self.facts = n, title, [], []

    def need(self, ok: bool, what: str) -> None:
        if not ok:
            self.problems.append(what)

    def fact(self, what: str) -> None:
        self.facts.append(what)


def fresh(a, label: str, files=FILES, builds: bool = True, where: str = "") -> P.Project:
    """builds: every compile of this fixture must succeed, so a fixture the
    compiler rejects cannot pass a row by failing the same way each time.
    where: the directory's name (the library key holds the source path, so
    keys are only comparable between compiles in one directory)."""
    pr = P.Project(a.gti, a.work / (where or label), files, P.new_namespace(label))
    pr.must_build = builds
    return pr


def by_name(res: P.Result) -> dict[str, list]:
    out: dict[str, list] = {}
    for r in res.requests.values():
        if r.name:
            out.setdefault(r.name, []).append(r)
    return out


def baseline(pr: P.Project, *args, **env) -> P.Result:
    """The same compile with persistent caching off (and replay off)."""
    return pr.compile(*args, GTI_MACRO_DISABLE_CACHE="1", GTI_MACRO_DISABLE_REPLAY="1", **env)


def row1(a, row: Row) -> None:
    pr = fresh(a, "row1")
    cold = pr.compile()
    row.need(cold.rc == 0 and cold.counts["compiled"] >= 1, f"cold compile: rc {cold.rc} {cold.counts}")
    pr.write("main.gti", MAIN.replace("ident!({1 + 1})", "ident!({2 + 3})"))
    warm = pr.compile()
    c = warm.counts
    row.fact(f"cold {cold.counts}; changed tokens {c}")
    row.need(warm.outcome == baseline(pr).outcome, "outcome differs from caching disabled")
    row.need(c["staged"] == 0, f"full staging repeated: staged {c['staged']}")
    row.need(c["compiled"] == 0 and c["linked"] == 0, f"recompiled: {c}")
    changed = by_name(warm).get("ident", [])
    row.need(any(r.work == "load" and r.executions == 1 for r in changed),
             f"the changed call did not load and execute: {[(r.work, r.executions) for r in changed]}")
    row.need(all(r.work == "replay" for n, rs in by_name(warm).items() if n != "ident" for r in rs),
             "an unchanged call did more than replay")


def row2(a, row: Row) -> None:
    pr = fresh(a, "row2")
    pr.compile()
    again = pr.compile()
    c = again.counts
    row.fact(f"unchanged {c}")
    row.need(c["replayed"] == c["requests"] and c["requests"] > 0, f"not all replayed: {c}")
    row.need(all(c[k] == 0 for k in ("staged", "compiled", "linked", "loaded", "executed")), f"work done: {c}")
    row.need(again.outcome == baseline(pr).outcome, "replayed outcome differs from a fresh run")


def row3(a, row: Row) -> None:
    pr = fresh(a, "row3")
    cold = pr.compile()
    key = {r.name: r.key for r in cold.requests.values() if r.name}
    pr.write("theme.txt", "tan")
    warm = pr.compile()
    c = warm.counts
    row.fact(f"theme edited {c}")
    row.need(warm.program_out != cold.program_out, "the theme edit did not change the result")
    row.need(warm.outcome == baseline(pr).outcome, "outcome differs from caching disabled")
    th = by_name(warm).get("theme", [])
    row.need(any(r.executions == 1 and not r.compilations for r in th), "theme did not rerun without compiling")
    row.need(all(r.key in (None, key.get("theme")) for r in th), "theme's library key changed")
    row.need(all(r.key in (None, key.get(r.name)) for r in warm.requests.values() if r.name),
             "a library key changed on a theme edit")
    row.need(c["compiled"] == 0 and c["linked"] == 0, f"rebuilt on a theme edit: {c}")
    row.fact("staged per producer after the theme edit (reported, O3): "
             + ", ".join(f"{r.name} {r.staged}" for r in warm.requests.values() if r.name))


def row4(a, row: Row) -> None:
    for label, old, new in (("helper", "return v + BASE;", "return v + BASE + 1;"),
                            ("constant", "constexpr int BASE = 40;", "constexpr int BASE = 41;")):
        pr = fresh(a, f"row4-{label}")
        cold = pr.compile()
        k0 = {r.name: r.key for r in cold.requests.values() if r.name}
        pr.write("library.gti", LIBRARY.replace(old, new))
        warm = pr.compile()
        c = warm.counts
        row.fact(f"{label} edited {c}")
        row.need(warm.outcome == baseline(pr).outcome, f"{label}: outcome differs from caching disabled")
        row.need(warm.program_out != cold.program_out, f"{label}: the edit did not change the result")
        sh = by_name(warm).get("shift", [])
        row.need(any(r.staged and r.compilations for r in sh), f"{label}: old producer not rejected and rebuilt")
        row.need(all(r.key != k0.get("shift") for r in sh if r.key), f"{label}: same library key after the edit")


def records(pr: P.Project, kind: str) -> list[Path]:
    root = dict(zip(P.KINDS, P.roots(pr.namespace)))[kind]
    return sorted(p for p in root.rglob("*") if P.is_record(p)) if root.exists() else []


def bodies(files: list[Path]) -> set[str]:
    """Digests of the images the records hold now (64 bytes of tag first)."""
    return {hashlib.sha256(f.read_bytes()[64:]).hexdigest() for f in files}


def tampered(a, row: Row, label: str, damage) -> None:
    """Damage every library record: each must be refused as invalid before
    anything is loaded from it, rebuilt, and used the next time."""
    pr = fresh(a, f"row-{label}")
    cold = pr.compile(GTI_MACRO_DISABLE_REPLAY="1")
    libs = records(pr, "libraries")
    row.need(bool(libs), f"{label}: no library records after a cold compile")
    good = {l: l.read_bytes() for l in libs}
    damage(pr, libs)
    row.need(all(l.read_bytes() != good[l] for l in libs), f"{label}: a record was not changed by the test")
    bad = bodies(libs)
    after = pr.compile(GTI_MACRO_DISABLE_REPLAY="1")
    c = after.counts
    first: dict[str, object] = {}
    for r in after.requests.values():
        if r.key:
            first.setdefault(r.key, r)
    row.fact(f"{label}: {len(libs)} records, states {sorted(r.library or '-' for r in first.values())}, {c}")
    row.need(after.outcome == cold.outcome, f"{label}: outcome changed")
    row.need(set(first) == {l.name for l in libs}, f"{label}: the requests' keys are not the damaged records'")
    for k, r in first.items():
        # loads - compilations: loads of a saved image, not of the rebuilt one.
        row.need(r.library == "invalid" and r.compilations == 1 and r.loads - r.compilations == 0,
                 f"{label}: {r.name}: state={r.library} compiled={r.compilations} loaded={r.loads}, "
                 "expected refused (invalid), rebuilt, nothing loaded from the record")
    if label not in ("swapped", "foreign"):
        # Those two hold whole valid images of another library, whose
        # digest another request may load rightly; checked by key above.
        loaded = {i for r in after.requests.values() for i in r.images}
        row.need(not loaded & bad, f"{label}: a worker loaded the damaged image")
    healed = pr.compile(GTI_MACRO_DISABLE_REPLAY="1")
    row.need(healed.counts["compiled"] == 0 and healed.outcome == cold.outcome
             and all(r.library == "hit" for r in healed.requests.values() if r.name),
             f"{label}: the rebuilt generation is not used next time: {healed.counts}")


def row5(a, row: Row) -> None:
    # A record from another producer, and another namespace, under this key.
    def foreign(pr, libs):
        other = fresh(a, "row5-other", dict(FILES, **{"library.gti": LIBRARY.replace("BASE = 40", "BASE = 7")}))
        other.compile(GTI_MACRO_DISABLE_REPLAY="1")
        donor = records(other, "libraries")
        row.need(bool(donor), "row 5: no donor record")
        for lib in libs:
            if donor:
                lib.write_bytes(donor[0].read_bytes())
    tampered(a, row, "foreign", foreign)
    # A namespace filled by another compiler build (another commit, or
    # another build of this one): its records must not be used.
    pr = fresh(a, "row5-other-build")
    other = a.other_gti or P.rebuild(P.install(a.gti, a.work / "other-build"))
    old = P.Project(other, pr.where, FILES, pr.namespace)
    row.need(old.compile().rc == 0, "the other compiler did not compile the fixture")
    row.need(bool(records(pr, "libraries")), "the other compiler saved no library")
    mine = pr.compile()
    c = mine.counts
    row.fact(f"after another build's run: {c}")
    row.need(all(r.library == "miss" and r.proof == "miss" and not r.replayed
                 for r in {r.key: r for r in reversed([*mine.requests.values()]) if r.name}.values()),
             f"another build's records were used: {[(r.name, r.proof, r.library, r.replayed) for r in mine.requests.values()]}")
    row.need(mine.outcome == baseline(pr).outcome, "after another build's run: outcome differs")


def row6(a, row: Row) -> None:
    tampered(a, row, "truncated", lambda pr, libs: [l.write_bytes(l.read_bytes()[:len(l.read_bytes()) // 2]) for l in libs])
    tampered(a, row, "damaged", lambda pr, libs: [l.write_bytes(bytes(b ^ 0x5A if i % 97 == 0 else b
                                                                      for i, b in enumerate(l.read_bytes()))) for l in libs])

    def swapped(pr, libs):
        row.need(len(libs) > 1, "swapped: needs two records")
        saved = [l.read_bytes() for l in libs]
        for l, other in zip(libs, saved[1:] + saved[:1]):
            l.write_bytes(other)
    tampered(a, row, "swapped", swapped)
    # An abandoned temporary file beside each valid record, named as the
    # store names them: Temporary::writeBytes in src/driver/procedural_store.h,
    # ".pending-" and 32 hex digits. It must be ignored.
    pr = fresh(a, "row6-abandoned")
    cold = pr.compile(GTI_MACRO_DISABLE_REPLAY="1")
    libs = records(pr, "libraries")
    row.need(bool(libs), "abandoned temporary file: no records")
    for l in libs:
        (l.parent / f".pending-{secrets.token_hex(16)}").write_bytes(l.read_bytes()[:100])
    again = pr.compile(GTI_MACRO_DISABLE_REPLAY="1")
    row.fact(f"abandoned temporary files: {again.counts}")
    row.need(again.outcome == cold.outcome and again.counts["compiled"] == 0,
             f"abandoned temporary files: the records were not used: {again.counts}")
    interrupted(a, row)


def interrupted(a, row: Row) -> None:
    """A valid generation exists and a real publication of the same key is
    stopped half way: the compiler is killed while its temporary file is
    there. The valid generation must stay and be used.

    A compiler publishes only what it did not find, so the record is taken
    away while the second compiler looks for it, and put back (as another
    compiler that finished first would) once its worker is running."""
    pr = fresh(a, "row6-interrupted", IW.FILES)
    env = {"GTI_MACRO_DISABLE_REPLAY": "1"}
    cold = pr.compile(*IW.STEPS, **env)
    lib, = records(pr, "libraries")
    kept = pr.where / "generation"
    for attempt in range(1, 9):
        lib.rename(kept)
        p = pr.start(*IW.STEPS, out="interrupted", **env)
        for line in p.stderr:
            if line.startswith("macro-worker "):
                break
        kept.rename(lib)
        good = (lib.stat().st_ino, lib.read_bytes())
        caught = False
        while p.poll() is None:
            if any(x.name.startswith(".pending-") for x in os.scandir(lib.parent)):
                p.kill()  # our own compiler, started above
                caught = True
                break
        p.stderr.close()
        p.wait(timeout=60)
        left = [x for x in records(pr, "libraries") if x.name.startswith(".pending-")]
        same = (lib.stat().st_ino, lib.read_bytes()) == good
        # Interrupted for certain only if the temporary file is still there
        # and the record is the earlier file, not a replacement.
        if caught and left and same:
            break
        for x in left:
            x.rename(pr.where / f"left-{attempt}-{x.name}")
    else:
        row.need(False, "interrupted publication: never caught one in 8 attempts")
        return
    after = pr.compile(*IW.STEPS, **env)
    states = [r.library for r in after.requests.values() if r.name]
    row.fact(f"publication interrupted (attempt {attempt}, compiler exit {p.returncode}, "
             f"{left[0].stat().st_size} of {len(good[1])} bytes written): next call {states} {after.counts}")
    row.need(states == ["hit"] and after.counts["compiled"] == 0, f"interrupted: the earlier generation was not used: {states}")
    row.need(after.outcome == cold.outcome, "interrupted: outcome changed")
    row.need((lib.stat().st_ino, lib.read_bytes()) == good, "interrupted: the earlier generation was replaced")


def row7(a, row: Row) -> None:
    for label, args, env in (("env", (), {"GTI_MACRO_DISABLE_CACHE": "1"}), ("flag", ("--no-cache",), {})):
        # --no-cache belongs to gti build, so that case is a project.
        pr = fresh(a, f"row7-{label}", dict(FILES, **{"gti.toml": MANIFEST}) if args else FILES)
        r1 = pr.compile(*args, **env)
        row.need(not any(x.exists() for x in P.roots(pr.namespace)), f"{label}: disabled caching wrote records")
        # With records present, a disabled compile must neither read nor write them.
        pr.compile()
        before = P.snapshot(pr.namespace)
        r2 = pr.compile(*args, **env)
        row.need(P.snapshot(pr.namespace) == before, f"{label}: disabled caching changed the records")
        row.need(r2.counts["replayed"] == 0 and r2.counts["loaded"] == r2.counts["compiled"],
                 f"{label}: disabled caching reused persistent records: {r2.counts}")
        row.need(r1.outcome == r2.outcome == baseline(pr).outcome, f"{label}: outcome differs")
        if P.T.resident(r2.log):  # Phase 5: repeated calls may still share resident code, and here must
            keyed = [q.key for q in P.T.requests(r2.log).values() if q.executions]
            row.need(all(k and k != "unavailable" for k in keyed), f"{label}: a request without a library key: {keyed}")
            shared = r2.counts["executed"] - len(set(keyed))
            row.need(r2.counts["resident"] == shared and not r2.counts["retries"] and not P.T.resident_order(r2.log),
                     f"{label}: resident hits {r2.counts['resident']}, not {shared}: {P.T.resident_order(r2.log)[:3]}")
        row.fact(f"{label}: {r2.counts}")
        # Every engine but native, with records present and storage allowed:
    # no storage access in the trace, nothing on disk changed (Addendum 2).
    # Phase 7: the in-process JIT is gone, so the interpreter is the only
    # other engine. Its variables make the compiler stop before it reads or
    # writes anything (procedural_worker.cpp), checked here instead of a JIT row.
    for label, env in (("interpreter", {"GTI_MACRO_ENGINE": "interpreter"}),):
        pr = fresh(a, f"row7-{label.replace(' ', '-')}")
        empty = pr.compile(**env)
        row.need(not any(x.exists() for x in P.roots(pr.namespace)), f"{label}: created the namespace")
        native = pr.compile()
        before = P.listing(pr.namespace)
        r = pr.compile(**env)
        row.fact(f"{label}: storage reads and writes {P.T.storage_events(r.log)}, "
                 f"{len(before)} entries before and after")
        row.need(P.listing(pr.namespace) == before, f"{label}: the namespace changed")
        for x in (empty, r):
            row.need(P.T.storage_events(x.log) == 0, f"{label}: {P.T.storage_events(x.log)} storage accesses")
            row.need(x.outcome == native.outcome, f"{label}: outcome differs from native")
        row.need(r.counts["requests"] > 0 and r.counts["interpreted"] > 0, f"{label}: ran nothing: {r.counts}")
    # Said in every run, so a missing JIT row is not taken for a missed check.
    row.fact("in-process JIT: RETIRED in Phase 7 (no JIT row); the removed variables are checked instead")
    print("row 7: the in-process JIT row is retired (Phase 7); checked instead: GTI_NATIVE_MACROS and "
          "GTI_NATIVE_MACRO_TRACE stop the compiler", flush=True)
    for removed in ("GTI_NATIVE_MACROS", "GTI_NATIVE_MACRO_TRACE"):
        pr = fresh(a, f"row7-{removed.lower()}")
        before = P.listing(pr.namespace)
        # Directly, not pr.compile: the fixture must build there, and this must not.
        r = subprocess.run(pr.command(), cwd=pr.where, env=pr.env(**{removed: "1"}),
                           capture_output=True, text=True, timeout=300)
        row.fact(f"{removed}=1: compiler exit {r.returncode}")
        row.need(r.returncode == 1 and f"gti: {removed} was removed" in r.stderr,
                 f"{removed}: the compiler did not stop with the removal message: exit {r.returncode}")
        row.need(P.listing(pr.namespace) == before and not P.T.requests(r.stderr) and not (pr.where / "prog").exists(),
                 f"{removed}: it compiled or touched the store")


def row8(a, row: Row) -> None:
    pr = fresh(a, "row8")
    procs = [pr.start(out=f"prog{i}") for i in (1, 2)]
    outs = [p.communicate(timeout=600) for p in procs]
    rcs = [p.returncode for p in procs]
    row.need(rcs == [0, 0], f"concurrent writers: rc {rcs}: {[o[1][-300:] for o in outs]}")
    row.need(P.T.diagnostics(outs[0][1]) == P.T.diagnostics(outs[1][1]), "concurrent writers: diagnostics differ")
    files = P.snapshot(pr.namespace)
    partial = [f for f in files if any(t in Path(f).name.lower() for t in (".pending-", "tmp", "partial", "temp"))]
    row.need(not partial, f"partial files left: {partial}")
    third = pr.compile()
    c = third.counts
    row.fact(f"two writers then a third: {c}")
    row.need(c["replayed"] == c["requests"] and c["requests"] > 0, f"the third process did not replay: {c}")
    row.need(third.outcome == baseline(pr).outcome, "outcome differs from caching disabled")


STOP_LIBRARY = """export module table;
import std.string_view;
import std.syntax;

// std::to_string is not constexpr: one digit is enough to see a change.
constexpr std::string_view digit(int value) {
  int v = value % 10;
  if (v == 0) return "0";
  if (v == 1) return "1";
  if (v == 2) return "2";
  if (v == 3) return "3";
  if (v == 4) return "4";
  if (v == 5) return "5";
  if (v == 6) return "6";
  if (v == 7) return "7";
  if (v == 8) return "8";
  return "9";
}

constexpr int climb(int v) {
  mut int x = 2147483000;
  for (mut int i = 0; i < 1000; i++) { x = x + v; }
  return x;
}

export #macro(proc) std::syntax::expr shift(std::syntax::tokens input) {
  auto at = std::syntax::location(input, 0u64, 1u64);
  return std::syntax::parse(std::syntax::literal(digit(climb(int(std::syntax::size(input)))), at));
}
"""
STOP_MAIN = """import "library.gti";
int main() { return shift!({a b c}); }
"""
STOPPED = re.compile(r"library\.gti:(\d+):(\d+): note: Evaluation stopped here")


def row9(a, row: Row) -> None:
    """The stop position after an edit that only moves lines, on warm runs:
    replay allowed, and loading the saved library."""
    for label, name, old, new, moved in (
            ("helper moved", "library.gti", "constexpr int climb", "\n\nconstexpr int climb", 2),
            ("caller moved", "main.gti", "int main()", "\n\n\nint main()", 0)):
        for how, env in (("replay allowed", {}), ("library only", {"GTI_MACRO_DISABLE_REPLAY": "1"})):
            files = {"library.gti": STOP_LIBRARY, "main.gti": STOP_MAIN}
            pr = fresh(a, f"row9-{name[:4]}-{len(env)}", files, builds=False)
            cold = pr.compile(**env)
            at = STOPPED.findall(cold.log)
            if len(at) != 1:
                row.need(False, f"the fixture does not stop in the helper: {P.T.diagnostics(cold.log)}")
                return
            pr.write(name, files[name].replace(old, new, 1))
            warm = pr.compile(**env)
            now, fresh_run = STOPPED.findall(warm.log), baseline(pr)
            row.fact(f"{label}, {how}: {at} -> {now}, {warm.counts}")
            row.need(now == [(str(int(at[0][0]) + moved), at[0][1])], f"{label}, {how}: wrong stop position {now}")
            row.need(warm.outcome == fresh_run.outcome, f"{label}, {how}: diagnostics differ from caching disabled")


ROWS = {1: ("new process, changed tokens", row1), 2: ("unchanged invocation", row2),
        3: ("theme edited", row3), 4: ("helper body / baked constant edited", row4),
        5: ("foreign record", row5), 6: ("damaged, swapped, truncated, interrupted", row6),
        7: ("caching disabled (env and --no-cache)", row7), 8: ("concurrent writers", row8),
        9: ("an edit that only moves a line", row9)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("gti", type=Path)
    ap.add_argument("work", type=Path)
    ap.add_argument("--rows", default=",".join(map(str, ROWS)))
    ap.add_argument("--json", type=Path)
    ap.add_argument("--other-gti", type=Path, help="another compiler build with saved macros, for row 5 "
                    "(default: a copy of GTI with the same code and other bytes)")
    a = ap.parse_args()
    a.gti, a.work = a.gti.resolve(), a.work.resolve()
    a.other_gti = a.other_gti and a.other_gti.resolve()
    a.work.mkdir(parents=True, exist_ok=True)
    P.guard(256 << 20)
    watch = P.Watch()
    report, bad = {}, 0
    for n in [int(x) for x in a.rows.split(",") if x]:
        title, fn = ROWS[n]
        row = Row(n, title)
        try:
            fn(a, row)
        except Exception as e:  # a crash is a failure, with its reason
            row.problems.append(f"{type(e).__name__}: {e}")
        finally:
            P.retire_mine()
        ok = not row.problems
        bad += not ok
        print(f"{'PASS' if ok else 'FAIL'}: row {n} {title}: " + "; ".join(row.facts + row.problems))
        report[n] = {"title": title, "pass": ok, "facts": row.facts, "problems": row.problems}
    w = watch.finish()
    bad += w["default_changed"] or bool(w["not_moved"])
    if a.json:
        a.json.write_text(json.dumps({"rows": report, "gti_sha256": P.sha(a.gti), "platform": sys.platform, **w},
                                     indent=1))
    print(f"phase 6 table: {len(report)} rows, {bad} failing")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
