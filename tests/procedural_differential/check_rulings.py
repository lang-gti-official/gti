#!/usr/bin/env python3
"""Stop a run on failing rows, except exact names ruled in rulings.json.

    check_rulings.py SUMMARY.json...            (lifetimes summaries)
    check_rulings.py --final SUMMARY.json...    (the final head)
    check_rulings.py --probes RUN2_OUTPUT.log   (run2.py output)

Prints each ruled row on its own line with its ruling and whether its
requirement holds; prints every other row in a failing class. Exits 3 if
any unruled row is in a failing class or a ruled row's requirement no
longer holds, else 0.

Pending: a row where the interpreter completes and native refuses is a
refusal of a program the interpreter runs. Before the final head it is
listed as pending, keyed by the refusal (the fix it waits for), and does
not stop a run; with --final every such row blocks, in every family.
A dormant row whose unreached gate matches while its reached gate is
still pending blocks always: native has started accepting the macro
without implementing the operation.
"""
from __future__ import annotations
import argparse, ast, collections, json, re, sys
from pathlib import Path

FAILING = {"native-fails-elsewhere", "native-value-diff", "native-accepts",
           "runtime-diff", "native-nondeterministic", "worker-terminated",
           "interpreter-missing", "sweep-diff", "native-refuses-wrong-stage"}
# A side that is not a run of its engine, or made a request and has no
# execution record (verifier V37, V40): never compared, so no ruling, gap,
# waiting entry or not_applicable entry excuses it, in any profile.
# "native-did-not-finish" (verifier V44) is a fault, not a not-run: a
# request host-unavailable again when rerun alone. It blocks the same way,
# before any ruling.
NOT_RUN = {"host-unavailable", "native-did-not-finish", "wrong-engine",
           "request-without-execution", "native-not-run"}
# Classes a waiting row may hold before its fix: both engines alike.
WAITING_OK = {"both-unstaged", "both-refuse-staging"}
BOTH_REFUSE = WAITING_OK
# Classes and rulings that stand in for interpreter bugs; all temporary
# until the owner-approved interpreter fix on main (index check, moved-from
# assignment, conditional temporaries, destroy() hiding the step limit).
INTERPRETER_BUG_CLASSES = {"known-interpreter-bug",
                           "known-interpreter-bug-heap-partial-move",
                           "known-interpreter-bug-payload-reassign",
                           "known-interpreter-bug-pointer-array"}
INTERPRETER_BUG_RULINGS = {"known-moved-from", "known-conditional-temporary",
                           "known-provenance-loan-after-move",
                           "known-payload-reassign"}
MOVED_FROM = "Constant destruction requires an available source body"
RULINGS = json.loads((Path(__file__).parent / "rulings.json").read_text())
# Set by --final. Under it a row with no repeated native run is not "twice
# alike" (verifier V6 finding 4).
FINAL = False
PROFILE_ERROR = ("error[GTI-S2124]: This operation is outside the procedural "
                 "constant-execution profile.")


def repeat_alike(r: dict, n: dict) -> bool:
    """Native ran twice alike: the repeat equals the first run. A row with
    no repeat passes only outside --final."""
    rep = r.get("native_repeat")
    if rep is None:
        return not FINAL
    return bool(n.get("exec")) and list(rep) == list(n["exec"])


def conditional_temporary(r: dict, ru: dict, rows: dict) -> bool:
    """Coordinator ruling (Phase 4, ffc83d933): a scalar temporary bound to
    a reference parameter inside an evaluated conditional operand. The
    interpreter stops with failure 3 at exactly the recorded tuple (so a
    fixed interpreter breaks the ruling loudly); native completes, or
    fails, twice alike. An /ok row: native completes with the compiled
    program's value. A /fail row: native's failure is the one the same row
    with the temporary named gets (failure, function, then the block and
    instruction or, where the numbering differs, the statement evaluation
    stopped at)."""
    i, n = r["interpreter"], r["native"]
    if not (i.get("exec") and list(i["exec"]) == ru["interpreter"]
            and i["exec"][1] == 3 and n.get("exec")
            and repeat_alike(r, n)):
        return False
    if "reference" not in ru:
        return (r["class"] == "native-accepts" and n["exec"][1] == 0
                and r.get("native_value") is not None
                and r.get("native_value") == r.get("run_value"))
    ref = rows.get(ru["reference"])
    if not ref or ref["class"] != "match" or r["class"] != "native-fails-elsewhere":
        return False
    rn = ref["native"]
    same = list(n["exec"][1:3]) == list(rn["exec"][1:3])
    site = list(n["exec"][3:]) == list(rn["exec"][3:]) or (
        n.get("stop") is not None and n.get("stop") == rn.get("stop"))
    return same and site


def pending_cause(r: dict) -> str | None:
    """The refusal a row waits for, if the interpreter completes it and
    native refuses."""
    i, n = r.get("interpreter") or {}, r.get("native") or {}
    if not r["class"].startswith("native-refuses"):
        return None
    if not i.get("exec") or i["exec"][1] != 0:
        return None
    d = (n.get("diag") or ["?"])[0]
    d = d.split("procedural host: ")[-1]
    return re.sub(r"instruction \d+", "instruction N", d)


PROFILE = ("GTI-S2124: This operation is outside the procedural constant-"
           "execution profile.")


def bound_proof(k: str, r: dict, source: dict) -> tuple[dict | None, str]:
    """The index_check.json entry for row k, only if it was made for this
    row's result: the recorded interpreter and native tuples and the
    compiler's hash must equal the row's and its summary's (verifier V2
    finding 2: an old proof must not excuse a new result)."""
    ic = source[k].parent / "index_check.json"
    e = json.loads(ic.read_text()).get(k) if ic.exists() else None
    if not e:
        return None, "no proof (run index_check.py beside the summary)"
    want = {"interpreter_exec": r["interpreter"].get("exec"),
            "native_exec": r["native"].get("exec"),
            "gti_sha256": SUMMARY_SHA.get(source[k])}
    if want["gti_sha256"] is None:
        return None, "summary has no gti_sha256 (rerun lifetimes.py)"
    for f, v in want.items():
        if e.get(f) != v:
            return None, f"stale proof: {f} {e.get(f)} != row {v}"
    if not e.get("ok"):
        return None, f"proof fails: {e.get('detail')}"
    return e, ""


SUMMARY_SHA: dict = {}


def index_check_reads_row(k: str, r: dict, ru: dict, rows: dict,
                          source: dict) -> tuple[bool, str]:
    """Coordinator ruling (7549f25c3): the interpreter's index check reads
    the whole element and fails 3 when something below it was moved. All
    of: (1) the interpreter fails 3 in the helper with exactly PROFILE;
    (2) index_check.py, run beside the row's summary, found from canonical
    MIR that the failing instruction is an index check with an earlier move
    below the checked element; (3) native completes and its macro value
    equals the ordinary program's, or the recorded hand value when the
    ordinary program cannot be built; (4) the flat-array twin matches."""
    ie, ne = r["interpreter"].get("exec") or [], r["native"].get("exec") or []
    if not (len(ie) == 5 and ie[1] == 3 and ie[2] == 2
            and list(r["interpreter"].get("diag") or []) == [PROFILE]):
        return False, f"interpreter {ie} {r['interpreter'].get('diag')}"
    if not (len(ne) == 5 and ne[1] == 0):
        return False, f"native {ne}"
    e, why = bound_proof(k, r, source)
    if not e:
        return False, f"index check: {why}"
    want = e.get("ordinary_value") or ru.get("hand_value")
    if want is None or e.get("native_value") != want:
        return False, f"native value {e.get('native_value')} != {want}"
    twin = rows.get(ru["twin"])
    if not twin or twin["class"] != "match":
        return False, f"twin {ru['twin']}: {twin and twin['class']}"
    return True, ""


MACRO_NAME = re.compile(r"'m_\d+'")


def index_check_fail_row(k: str, r: dict, okey: str, ru: dict, rows: dict,
                         source: dict) -> tuple[bool, str]:
    """Coordinator ruling (7549f25c3) for the /fail variant of a listed lang
    row: (1) the /ok row passes the class in full; (2) the interpreter's
    tuple and message equal the /ok row's (it stopped at the same index
    check); (3) native fails 5 at the appended past-end write, identified
    from the MIR by index_check.py, with the diagnostic the twin's /fail
    row gives in both engines (macro names aside); (4) the twin's /fail
    row matches."""
    if okey not in rows:
        return False, "the /ok row was not run"
    ok, why = index_check_reads_row(okey, rows[okey], ru, rows, source)
    if not ok:
        return False, f"/ok row: {why}"
    o = rows[okey]["interpreter"]
    if (r["interpreter"].get("exec"), r["interpreter"].get("diag")) != \
            (o.get("exec"), o.get("diag")):
        return False, f"interpreter {r['interpreter'].get('exec')} != /ok {o.get('exec')}"
    ne = r["native"].get("exec") or []
    if not (len(ne) == 5 and ne[1] == 5):
        return False, f"native {ne}"
    e, why = bound_proof(k, r, source)
    if not e:
        return False, f"tail check: {why}"
    tk = ru["twin"].replace("/ok/x/one/lang/", "/fail/x/one/lang/")
    t = rows.get(tk)
    if not t or t["class"] != "match":
        return False, f"twin /fail {tk}: {t and t['class']}"
    norm = lambda d: [MACRO_NAME.sub("'m'", x) for x in d or []]
    if not (norm(r["native"].get("diag")) == norm(t["native"].get("diag"))
            == norm(t["interpreter"].get("diag"))):
        return False, f"diagnostic {r['native'].get('diag')} != twin {t['native'].get('diag')}"
    return True, ""


def tuples(r: dict) -> str:
    return (f"interpreter {r['interpreter'].get('exec')} "
            f"{(r['interpreter'].get('diag') or [''])[:1]} native "
            f"{r['native'].get('exec')} {(r['native'].get('diag') or [''])[:1]}")


def final_gate(rows: dict, source: dict, expect: set,
               no_interpreter_bugs: bool) -> int:
    """The final profile, fail-closed (verifier V2 finding 1). A row passes
    only as (1) class match, (2) an exact named ruling in rulings.json whose
    conditions all hold, or (3) an exact not_applicable row (both engines
    refuse with exactly the recorded diagnostic). Everything else blocks:
    unknown classes, invalid programs, known_gaps rows, waiting rows, and
    interpreter-bug rows not named in rulings.json. Every expected row must
    be present, so an empty or partial run blocks. Each excused row prints
    both tuples."""
    bad = 0
    if not expect:
        print("BLOCKER: --final needs --expect (the expected rows, from "
              "lifetimes.py --list-chosen with the run's options)")
        bad += 1
    if not rows:
        print("BLOCKER: no rows")
        bad += 1
    for k in sorted(expect - rows.keys()):
        print(f"BLOCKER: expected row missing: {k}")
        bad += 1
    ruled = RULINGS["lifetimes"]
    na = RULINGS.get("not_applicable", {})
    index_rows = RULINGS.get("index_check_reads_row", {})
    accepted = collections.Counter()
    for k in sorted(rows):
        r = rows[k]
        if r["class"] in NOT_RUN:
            print(f"BLOCKER: {k}: {r['class']}; {tuples(r)}")
            bad += 1
            continue
        okey = k.replace("/fail/x/one/lang/", "/ok/x/one/lang/")
        named = None
        if okey != k and okey in index_rows:
            named = "known-index-check-reads-row (/fail)"
            ok, why = index_check_fail_row(k, r, okey, index_rows[okey], rows, source)
        elif k in index_rows:
            named = "known-index-check-reads-row"
            ok, why = index_check_reads_row(k, r, index_rows[k], rows, source)
        elif k in ruled:
            named = ruled[k]["require"]
            ok, why = ruling_holds(k, r, ruled[k], rows), ""
        if named and no_interpreter_bugs and (
                named.startswith("known-index-check") or named in INTERPRETER_BUG_RULINGS):
            print(f"BLOCKER (needs interpreter fix, {named}): {k}: {tuples(r)}")
            bad += 1
            continue
        if named:
            if ok:
                accepted[named] += 1
                print(f"excused ({named}): {k}: {tuples(r)}")
            else:
                print(f"BLOCKER: {named} does not hold: {k}: {why}; {tuples(r)}")
                bad += 1
            continue
        if r["class"] == "match":
            accepted["match"] += 1
            continue
        if k in na and r["class"] in BOTH_REFUSE and [
                r["interpreter"].get("diag") or [], r["native"].get("diag") or []] == [
                na[k]["diagnostic"], na[k]["diagnostic"]]:
            accepted["not_applicable"] += 1
            print(f"excused (not_applicable, {na[k]['group']}): {k}: {tuples(r)}")
            continue
        print(f"BLOCKER: {k}: {r['class']}; {tuples(r)}")
        bad += 1
    for c, n in sorted(accepted.items()):
        print(f"accepted: {c}: {n}")
    return bad


def ruling_holds(k: str, r: dict, ru: dict, rows: dict) -> bool:
    req = ru["require"]
    if req == "native-equals-interpreter":
        # Only the running program differs: the class is runtime-diff and
        # native's trace and diagnostics equal the interpreter's, twice
        # alike (verifier V6 finding 1).
        i, n = r["interpreter"], r["native"]
        return (r["class"] == "runtime-diff"
                and bool(n.get("exec"))
                and list(n["exec"]) == list(i.get("exec") or [])
                and list(n.get("diag") or []) == list(i.get("diag") or [])
                and repeat_alike(r, n))
    if req == "known-moved-from":
        return (r["class"] == "native-accepts"
                and r["native"]["exec"][1] == 0
                and repeat_alike(r, r["native"])
                and r.get("native_value") is not None
                and r.get("native_value") == r.get("run_value")
                and r["interpreter"]["exec"][1] == 1
                and any(MOVED_FROM in d for d in r["interpreter"]["diag"]))
    if req == "known-conditional-temporary":
        return conditional_temporary(r, ru, rows)
    if req == "known-payload-reassign":
        # The moved-from payload ruling in its failure-3 form: the exact
        # recorded interpreter stop with exactly PROFILE, native completes
        # (twice alike if repeated) with the compiled program's value.
        i, n = r["interpreter"], r["native"]
        return (r["class"] == "known-interpreter-bug-payload-reassign"
                and list(i.get("exec") or []) == ru["interpreter"]
                and list(i.get("diag") or []) == [PROFILE]
                and n.get("exec") and n["exec"][1] == 0
                and repeat_alike(r, n)
                and r.get("native_value") is not None
                and r.get("native_value") == r.get("run_value"))
    return False


def lifetimes(files: list[Path], final: bool = False,
              no_interpreter_bugs: bool = False,
              expect: set | None = None) -> int:
    rows, bad, source = {}, 0, {}
    for f in files:
        d = json.loads(f.read_text())
        rows.update(d["results"])
        source.update({k: f for k in d["results"]})
        SUMMARY_SHA[f] = d.get("gti_sha256")
        # Native requests the host could not run (A's 864d3ad0e), owned by
        # a row or not: the run must have none. A summary from before the
        # count cannot show 0, so --final refuses it.
        for key, what in (("host_unavailable", "host-unavailable runs"),
                          ("native_did_not_finish", "native did not finish (host "
                           "unavailable again when rerun alone)")):
            hu = d.get(key)
            if hu or (hu is None and final):
                print(f"BLOCKER: {f}: {what}: "
                      f"{'not recorded (rerun lifetimes.py)' if hu is None else hu}")
                bad += 1
        # A partial run: a chosen row with neither a result nor a skip.
        chosen = d.get("chosen_keys")
        if chosen is None:
            if final:
                print(f"BLOCKER: {f}: no chosen_keys (rerun lifetimes.py); "
                      "a partial run cannot be detected")
                bad += 1
        else:
            gone = [k for k in chosen if k not in d["results"]
                    and k not in (d.get("skipped") or {})]
            for k in gone[:20]:
                print(f"BLOCKER: chosen but no result (partial run): {k}")
            bad += len(gone)
        # A row the harness could not build (its generated program does not
        # compile) is a harness bug that hides coverage: it blocks.
        for k, why in sorted((d.get("skipped") or {}).items()):
            print(f"BLOCKER: skipped by the harness: {k}: {str(why)[:160]}")
            bad += 1
    ruled = RULINGS["lifetimes"]
    waiting = RULINGS.get("waiting", {})
    not_applicable = RULINGS.get("not_applicable", {})
    na_seen, unexplained = collections.Counter(), 0
    wait_seen = collections.Counter()
    gaps = RULINGS.get("known_gaps", {})
    gap_seen = collections.Counter()
    index_rows = RULINGS.get("index_check_reads_row", {})
    index_seen = 0
    needs = collections.Counter()
    if final:
        return bad + final_gate(rows, source, expect or set(),
                                no_interpreter_bugs)
    for k in sorted(rows):
        r = rows[k]
        if r["class"] in NOT_RUN:
            print(f"BLOCKER: {k}: {r['class']} (not a run of its engine); interpreter "
                  f"{r['interpreter'].get('exec')} native {r['native'].get('exec')}")
            bad += 1
            continue
        if no_interpreter_bugs:
            # Temporary classes for interpreter bugs that the approved fix
            # on main removes: when it lands, this list must be empty.
            okey = k.replace("/fail/x/one/lang/", "/ok/x/one/lang/")
            req = RULINGS["lifetimes"].get(k, {}).get("require")
            cls = ("known-index-check-reads-row" if k in index_rows or okey in index_rows else
                   r["class"] if r["class"] in INTERPRETER_BUG_CLASSES else
                   req if req in INTERPRETER_BUG_RULINGS else None)
            if cls:
                needs[cls] += 1
                print(f"BLOCKER (needs interpreter fix, {cls}): {k}")
                bad += 1
                continue
        okey = k.replace("/fail/x/one/lang/", "/ok/x/one/lang/")
        if okey != k and okey in index_rows:
            ok, why = index_check_fail_row(k, r, okey, index_rows[okey], rows, source)
            if ok:
                index_seen += 1
                print(f"excused (known-index-check-reads-row /fail): {k}: {tuples(r)}")
            else:
                print(f"BLOCKER: known-index-check-reads-row (/fail): {k}: {why}")
                bad += 1
            continue
        if k in index_rows:
            ok, why = index_check_reads_row(k, r, index_rows[k], rows, source)
            if ok:
                index_seen += 1
                print(f"excused (known-index-check-reads-row): {k}: {tuples(r)}")
            else:
                print(f"BLOCKER: known-index-check-reads-row: {k}: {why}")
                bad += 1
            continue
        if k in waiting:
            # Same in both engines now, but waiting for a compiler fix;
            # once it lands the row must match (with the program's value).
            w = waiting[k]["fix"]
            if r["class"] == "match":
                print(f"waiting resolved ({w}): {k}")
            elif r["class"] in WAITING_OK and not final:
                wait_seen[w] += 1
                print(f"excused (waiting, {w}): {k}: {tuples(r)}")
            else:
                print(f"BLOCKER: waiting row ({w}): {k}: {r['class']}")
                bad += 1
            continue
        if k in ruled:
            req = ruled[k]["require"]
            ok = ruling_holds(k, r, ruled[k], rows)
            print(f"ruled {'ok' if ok else 'CHANGED'}: {k}: {r['class']}; "
                  f"interpreter {r['interpreter']['exec']} native "
                  f"{r['native']['exec']}; requires {req}")
            bad += not ok
        elif k in gaps and r["class"] in FAILING:
            gap_seen[gaps[k]["gap"]] += 1
            print(f"known gap ({gaps[k]['gap']}): {k}: {r['class']}; "
                  f"interpreter {r['interpreter']['exec']} native "
                  f"{r['native']['exec']}")
        elif k in gaps:
            print(f"known gap now {r['class']} ({gaps[k]['gap']}): {k}")
        elif r["class"] in FAILING:
            print(f"BLOCKER: {k}: {r['class']}; interpreter "
                  f"{r['interpreter']['exec']} native {r['native']['exec']}")
            bad += 1
        elif r["class"] in BOTH_REFUSE:
            # Both engines refuse: accepted only on waiting (handled above)
            # or not_applicable, whose diagnostic must still be exactly the
            # one recorded. Anything else blocks at the final head.
            na = not_applicable.get(k)
            diag = [r["interpreter"].get("diag") or [],
                    r["native"].get("diag") or []]
            if na and diag == [na["diagnostic"], na["diagnostic"]]:
                na_seen[na["group"]] += 1
                print(f"excused (not_applicable, {na['group']}): {k}: {tuples(r)}")
            elif na:
                print(f"BLOCKER: not_applicable diagnostic changed: {k}: {diag}")
                bad += 1
            else:
                unexplained += 1
                if final:
                    print(f"BLOCKER (final, both refuse, unexplained): {k}: "
                          f"{(diag[0] or [''])[0]}")
                    bad += 1
    for c, n in sorted(needs.items()):
        print(f"rows still needing interpreter-bug class {c}: {n}")
    if index_seen:
        print(f"known-index-check-reads-row: {index_seen}")
    for g, c in sorted(na_seen.items()):
        print(f"not applicable rows: {g}: {c}")
    if unexplained:
        print(f"both-refuse rows with no ruling (block at --final): {unexplained}")
    pending = collections.Counter()
    for k in sorted(rows):
        cause = pending_cause(rows[k])
        if cause and k not in ruled and k not in gaps:
            pending[cause] += 1
            if final:
                print(f"BLOCKER (final, interpreter completes): {k}: {cause}")
                bad += 1
        if "/dormant/" not in k:
            continue
        if "/unreached/" in k and rows[k]["class"] == "match":
            reached = k.replace("/unreached/", "/reached/")
            if reached in rows and pending_cause(rows[reached]):
                print(f"BLOCKER: {k}: unreached matches while {reached} is "
                      f"still refused ({pending_cause(rows[reached])})")
                bad += 1
    for g, c in sorted(gap_seen.items()):
        print(f"known gap rows: {g}: {c}")
    for w, c in sorted(wait_seen.items()):
        print(f"waiting rows: {w}: {c}")
    for p, c in sorted(pending.items(), key=lambda x: -x[1]):
        print(f"pending rows: {p}: {c}")
    return bad


def probes(log: Path, final: bool = False, no_interpreter_bugs: bool = False) -> int:
    """run2.py output against rulings.json "probes". Under --final (no
    --expect needed: the ruled names are the expected list) a ruling whose
    status is still awaiting an explanation blocks, and so does any
    unruled DIFF or NONDET (verifier V6 finding 3)."""
    ruled, bad, cur, outs = RULINGS["probes"], 0, None, {}
    for line in log.read_text().splitlines():
        # IMPROVED: PD_CRITERION=1 runs only (PROFILE=native, 2026-12-20).
        m = re.match(r"(SAME|IMPROVED|EXCUSED|DIFF|NONDET|NOTRUN|FAULT) (\S+)", line)
        if m:
            cur = m.group(2)
            outs[cur] = {"verdict": m.group(1), "aot": []}
            continue
        m = re.match(r"\s+aot (\[.*?\]) .*out=(\[.*\]|None)\s*$", line)
        if cur and m:
            outs[cur]["aot"].append(ast.literal_eval(m.group(2)))
            outs[cur].setdefault("aot_exec", []).append(ast.literal_eval(m.group(1)))
            continue
        m = re.match(r"\s+interpreter (\[.*?\]) (\[.*\]) out=", line)
        if cur and m:
            outs[cur]["interpreter"] = (ast.literal_eval(m.group(1)),
                                        ast.literal_eval(m.group(2)))
    for name, o in sorted(outs.items()):
        if o["verdict"] == "NOTRUN":
            # Verifier V39: a run of another engine is never evidence.
            print(f"BLOCKER (not run under the engine asked for): {name}")
            bad += 1
            continue
        if o["verdict"] == "FAULT":
            # Verifier V44: host unavailable again when rerun alone.
            print(f"BLOCKER (native did not finish): {name}")
            bad += 1
            continue
        if name in ruled:
            vals = o["aot"] or []
            ok = bool(vals) and all(v and len(v) == 2 and v[0] == v[1]
                                    for v in vals)
            if ruled[name]["require"] == "known-provenance-loan-after-move":
                # R5 (addendum 2): the pinned interpreter stop with exactly
                # the profile message, native twice alike and completing.
                it, idiag = o.get("interpreter") or ([], [])
                ax = o.get("aot_exec") or []
                ok = (ok and o["verdict"] == "DIFF"
                      and [list(map(int, t)) for t in it] == [ruled[name]["interpreter"]]
                      and bool(idiag) and idiag[0].endswith(PROFILE_ERROR)
                      and len(ax) == 2 and ax[0] == ax[1] and len(ax[0]) == 1
                      and int(ax[0][0][1]) == 0)
            if o["verdict"] in ("SAME", "IMPROVED", "EXCUSED"):
                ok = True  # now agrees with the interpreter too
            print(f"ruled {'ok' if ok else 'CHANGED'}: {name}: {o['verdict']}"
                  f"; native out {vals}; requires {ruled[name]['require']}")
            bad += not ok
            if no_interpreter_bugs and ruled[name]["require"] in INTERPRETER_BUG_RULINGS and o["verdict"] not in ("SAME", "IMPROVED", "EXCUSED"):
                print(f"BLOCKER (needs interpreter fix, {ruled[name]['require']}): {name}")
                bad += 1
            status = ruled[name].get("status", "")
            if final and ok and o["verdict"] not in ("SAME", "IMPROVED", "EXCUSED") and status:
                print(f"BLOCKER (final, ruling {status}): {name}")
                bad += 1
        elif final and o["verdict"] not in ("SAME", "IMPROVED", "EXCUSED"):
            print(f"BLOCKER (final, unruled {o['verdict']}): {name}")
            bad += 1
    for name in ruled:
        if name not in outs:
            print(f"ruled MISSING: {name}")
            bad += 1
    return bad


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("summaries", type=Path, nargs="*")
    ap.add_argument("--probes", type=Path)
    ap.add_argument("--final", action="store_true",
                    help="the final head: every pending row blocks")
    ap.add_argument("--no-interpreter-bugs", action="store_true",
                    help="switch off every interpreter-bug class (they are "
                    "temporary until the interpreter fix on main) and list "
                    "the rows that still need one; any such row blocks")
    ap.add_argument("--expect", type=Path, nargs="*", default=[],
                    help="files of expected row keys (lifetimes.py "
                    "--list-chosen); required with --final")
    a = ap.parse_args()
    global FINAL
    FINAL = a.final
    # Ruling V10 (coordinator, 2026-12-18): the final run deletes every
    # interpreter-bug ruling. --final always implies --no-interpreter-bugs,
    # and nothing turns it back on.
    if a.final:
        a.no_interpreter_bugs = True
    expect = {l.strip() for f in a.expect for l in f.read_text().splitlines()
              if l.strip()}
    if a.final and not a.summaries and not a.probes:
        print("BLOCKER: --final with no summaries")
        print("rulings check: 1 blocking")
        return 3
    bad = (lifetimes(a.summaries, a.final, a.no_interpreter_bugs, expect)
           if a.summaries or (a.final and not a.probes) else 0) + \
        (probes(a.probes, a.final, a.no_interpreter_bugs) if a.probes else 0)
    print(f"rulings check: {bad} blocking")
    return 3 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
