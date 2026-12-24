#!/usr/bin/env python3
"""Mutation tests for the saved macro keys (goal-combined B1, from A3).

    mutations.py GTI WORKDIR [--only NAME,...] [--json OUT]

Each entry in mutations.json changes exactly one input between compiles in
separate processes and says what that input must do. Expansion replay is
off, so libraries are what is tested:

  key       the library key changes and the code is recompiled
  producer  the producer proof is rejected and restaged, and the key changes
            (helper bodies, baked constants)
  none      nothing is staged or compiled again and no key, record or outcome
            changes. With "both_orders", also in a second namespace with the
            input set in the FIRST process and unset in the second, and the
            image compiled with it has the same bytes as the one without
  limit     the limit is enforced; the library is not compiled again
  link      a variable of the caller's environment that the linker reads
            (A3 M1). Four empty namespaces: two without it, two with it. All
            keys and all images must be equal: the library must not depend on
            it. Then a compile with it, in a namespace filled without it, has
            the same outcome as one with caching off
  swap      the compiler file is replaced while it compiles (A3 M2). Whatever
            the old process saves must not be used by the new compiler (the
            same code with other bytes: another build of one commit)

An entry: {"name", "expect", "where": citation, and one of "env": {VAR:
value-or-null}, "args": [...], "edit": {"file", "old", "new"},
"program_args": [...]}; "platform" restricts it to darwin or linux. Exit 1 on
any mismatch and on an entry that cannot be applied."""
from __future__ import annotations

import argparse
import json
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import p6trace as T  # noqa: E402
import project as P  # noqa: E402
import table as TB  # noqa: E402

HERE = Path(__file__).resolve().parent
OFF = {"GTI_MACRO_DISABLE_REPLAY": "1"}


def images(name: str, label: str, seen: dict[str, str], r: P.Result) -> list[str]:
    """One key must always name one image, over every compile of an entry."""
    return [f"{label}: two images under one key {k[:12]}: {seen[k][:12]} and {v[:12]}"
            for k, v in T.image_of(r.log).items() if seen.setdefault(k, v) != v]


def none(a, m: dict, first: dict, second: dict, label: str, seen: dict) -> list[str]:
    """first and second: {"args", "env", "program_args", "edit"} of the two
    processes. The second must do no staging and no compilation."""
    why, pr = [], TB.fresh(a, f"mut-{m['name']}-{label}", where=f"mut-{m['name']}")
    x = pr.compile(*first.get("args", []), **{**OFF, **first.get("env", {})})
    if x.rc != 0:
        return [f"{label}: first compile failed (rc {x.rc}): {T.diagnostics(x.log)[:2]}"]
    if e := second.get("edit"):
        why += apply(pr, e)
    before = P.snapshot(pr.namespace)
    y = pr.compile(*second.get("args", []), program_args=tuple(second.get("program_args", ())),
                   **{**OFF, **second.get("env", {})})
    if not before:
        why.append(f"{label}: the first compile saved nothing")
    # On disk, so it holds with the trace off as well.
    if P.snapshot(pr.namespace) != before:
        why.append(f"{label}: the second compile saved or changed records")
    kx, ky = T.keys(x.log), T.keys(y.log)
    if set(ky) != set(kx):
        why.append(f"{label}: library keys changed: {kx[:2]} -> {ky[:2]}")
    if y.counts["compiled"] or y.counts["staged"]:
        why.append(f"{label}: compiled or staged again: {y.counts}")
    if y.outcome != x.outcome:
        why.append(f"{label}: outcome changed")
    return why + images(m["name"], label, seen, x) + images(m["name"], label, seen, y)


def apply(pr: P.Project, e: dict) -> list[str]:
    text = pr.read(e["file"])
    if e["old"] not in text:
        return [f"edit target not found in {e['file']}"]
    pr.write(e["file"], text.replace(e["old"], e["new"], 1))
    return []


def run_none(a, m: dict) -> list[str]:
    seen: dict[str, str] = {}
    why = none(a, m, {}, m, "unset then set", seen)
    if m.get("both_orders"):
        one = set(seen)
        why += none(a, m, m, {}, "set then unset", seen)
        if set(seen) != one or not one:
            why.append(f"the two orders share {len(one & set(seen))} of {len(seen)} library keys: "
                       "the images were not compared")
    return why


def run_changed(a, m: dict) -> list[str]:
    """key, producer, limit."""
    pr, why, exp = TB.fresh(a, f"mut-{m['name']}", builds=m.get("outcome") != "limit"), [], m["expect"]
    base = pr.compile(**OFF)
    if base.rc != 0:
        return [f"base compile failed (rc {base.rc}): {T.diagnostics(base.log)[:2]}"]
    if e := m.get("edit"):
        if bad := apply(pr, e):
            return bad
    env = {**OFF, **m.get("env", {})}
    after = pr.compile(*m.get("args", []), **env)
    k0, k1, c = set(T.keys(base.log)), set(T.keys(after.log)), after.counts
    if after.outcome != TB.baseline(pr, *m.get("args", []), **m.get("env", {})).outcome:
        why.append("outcome differs from caching disabled")
    if exp == "limit":
        if not k1 <= k0:
            why.append(f"the library key depends on the limit: {sorted(k1 - k0)[:2]}")
        if c["compiled"]:
            why.append(f"compiled again for a new limit: {c}")
        limited = any("limit" in d for d in T.diagnostics(after.log))
        if limited != (m.get("outcome") == "limit"):
            why.append(f"limit reported: {limited}, expected {m.get('outcome') == 'limit'}")
        return why
    if not k1 - k0:
        why.append("no library key changed")
    if not c["compiled"]:
        why.append(f"not compiled again: {c}")
    if exp == "producer" and not c["staged"]:
        why.append(f"producer not staged again: {c}")
    return why


def run_link(a, m: dict) -> list[str]:
    """MIR output, so the program's own link does not see the variable."""
    seen: dict[str, str] = {}
    why, outs, first = [], [], None
    for label, env in (("without 1", {}), ("without 2", {}), ("with 1", m["env"]), ("with 2", m["env"])):
        pr = TB.fresh(a, f"mut-{m['name']}-{label.replace(' ', '')}", builds=False, where=f"mut-{m['name']}")
        r = pr.compile("--emit-mir", run=False, **{**OFF, **env})
        first = first or pr
        if not r.counts["compiled"]:
            why.append(f"{label}: compiled no library: rc {r.rc} {T.diagnostics(r.log)[:2]}")
        outs.append((label, r))
        why += images(m["name"], label, seen, r)
    base = outs[0][1]
    for label, r in outs[1:]:
        if r.outcome != base.outcome:
            why.append(f"{label}: outcome differs: rc {r.rc} {T.diagnostics(r.log)[:2]}")
        if set(T.keys(r.log)) != set(T.keys(base.log)):
            why.append(f"{label}: library keys differ")
    warm = first.compile("--emit-mir", run=False, **{**OFF, **m["env"]})
    off = first.compile("--emit-mir", run=False, **{**OFF, **m["env"], "GTI_MACRO_DISABLE_CACHE": "1"})
    if warm.outcome != off.outcome:
        why.append(f"the outcome depends on the cache: warm rc {warm.rc}, caching off rc {off.rc}")
    return why


def run_swap(a, m: dict) -> list[str]:
    where = a.work / f"mut-swap-{int(time.time())}"
    pr = TB.fresh(a, "mut-swap")
    pr.gti = P.install(a.gti, where)
    new = P.copy(a.gti, pr.gti.with_name("gti.new"))
    P.rebuild(new)
    log = where / "old.log"
    with log.open("w") as f:
        p = subprocess.Popen(pr.command(out="old"), cwd=pr.where, env=pr.env(**OFF),
                             stdout=subprocess.DEVNULL, stderr=f)
        # The process image is loaded (Popen returns after exec). Stop it,
        # check it has reached no macro, replace the file, let it go on.
        os.kill(p.pid, signal.SIGSTOP)
        time.sleep(0.2)
        early = "macro-" in log.read_text()
        os.replace(new, pr.gti)
        os.kill(p.pid, signal.SIGCONT)
        rc = p.wait(timeout=600)
    why = ["the old compiler reached a macro before the replacement: run again"] if early else []
    old = log.read_text()
    if rc == 0 and not T.counts(old)["compiled"]:
        why.append("the old compiler compiled no library")
    r = pr.compile(**OFF)
    states = {q.key: (q.proof, q.library) for q in reversed([*r.requests.values()]) if q.name}
    if any(s != ("miss", "miss") for s in states.values()) or not states:
        why.append(f"the new compiler used what the replaced one saved: {sorted(states.values())}")
    if r.outcome != TB.baseline(pr).outcome:
        why.append("outcome differs from caching disabled")
    print(f"  swap: old compiler rc {rc}, saved {T.counts(old)['published']} libraries; new compiler {states and sorted(states.values())}")
    return why


RUNS = {"none": run_none, "key": run_changed, "producer": run_changed, "limit": run_changed,
        "link": run_link, "swap": run_swap}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("gti", type=Path)
    ap.add_argument("work", type=Path)
    ap.add_argument("--only")
    ap.add_argument("--list", type=Path, default=HERE / "mutations.json")
    ap.add_argument("--json", type=Path)
    a = ap.parse_args()
    a.gti, a.work = a.gti.resolve(), a.work.resolve()
    a.work.mkdir(parents=True, exist_ok=True)
    entries = json.loads(a.list.read_text())["mutations"]
    if a.only is not None:
        names = set(a.only.split(","))
        if unknown := names - {m["name"] for m in entries}:
            print(f"mutations: unknown {sorted(unknown)}")
            return 1
        entries = [m for m in entries if m["name"] in names]
    watch, bad, report = P.Watch(), 0, {}
    for m in entries:
        if m.get("platform", sys.platform) != sys.platform:
            print(f"SKIP: {m['name']} ({m['platform']} only)")
            report[m["name"]] = {"skipped": m["platform"]}
            continue
        try:
            why = RUNS[m["expect"]](a, m)
        except Exception as e:
            why = [f"{type(e).__name__}: {e}"]
        finally:
            P.retire_mine()
        bad += bool(why)
        report[m["name"]] = {"expect": m["expect"], "where": m.get("where"), "problems": why}
        print(f"{'PASS' if not why else 'FAIL'}: {m['name']} ({m['expect']}; {m.get('where', '?')})"
              + ("; " + "; ".join(why) if why else ""), flush=True)
    w = watch.finish()
    bad += w["default_changed"] or bool(w["not_moved"])
    if a.json:
        a.json.write_text(json.dumps({"mutations": report, "gti_sha256": P.sha(a.gti), "platform": sys.platform, **w},
                                     indent=1))
    print(f"mutations: {len(report)} entries, {bad} failing")
    return 1 if bad or not report else 0


if __name__ == "__main__":
    sys.exit(main())
