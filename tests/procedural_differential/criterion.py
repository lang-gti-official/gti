"""The Phase 4 exit criterion (owner decision 2026-12-20, verification.txt
NOTE and the verifier's clarifications), as one comparator for every
PROFILE=native part.

A run is a dict: rc, exec (the macro-execution tuple (steps, failure,
function, block, instruction), or None when no request ran), messages
(every error, warning and note with its location, charge_sweep.full_messages),
mir (the emitted MIR, or None), terminated (a signal, a crash or a
timeout) and not_run (why the trace is not a run of the requested engine,
or None).

1. Both complete: the same exit code, MIR (which holds the macro's value)
   and messages.
   Both fail: the same failure kind and messages. For a NON-limit failure
   (anything but 4) the messages include where evaluation stopped
   ("note: Evaluation stopped here." with its position): it must match. At
   a limit only the limit failure itself is compared; the stop position is
   recorded, not compared.
2. Native failing where the interpreter completes blocks.
   Native completing where the interpreter failed is an IMPROVEMENT only
   when the interpreter failed with 1 or 2 (an interpreter limitation); any
   other interpreter failure there means native gave a WRONG RESULT, and it
   blocks.
3. A crash, a signal, a timeout, worker death or a trace that is not the
   requested engine's blocks. A budget-exhausted run must be a clean
   ResourceLimit (limit_clean).
4. determinism_equal: two native runs of the same program and budget are
   byte-identical, with the same execution tuple (steps included).
Steps, block and instruction numbers are never compared."""
from __future__ import annotations

import re

import step_trace as ST

RESOURCE_LIMIT = 4
STOP_NOTE = "note: Evaluation stopped here."
# The diagnostics of a clean ResourceLimit: failure 4 with a step-limit
# detail (procedural-steps, mir-steps, bounded-limit) or with the label of
# the charge the limit hit (argument-exact, receiver-exact, ...: PR 1149 and
# 1155 label a step limit inside a check by that check; step_trace TEXTS).
STEP_IDS = ("procedural-steps", "mir-steps")
LIMIT_TEXT = re.compile(
    r"error\[GTI-S2124\]: (?:"
    + "|".join(re.escape(t) for t in ST.TEXTS.values() if t)
    + r"|The procedural macro '[^']*' exceeded the compiler's bounded evaluation limit\.)$")
STEP_TEXT = re.compile(
    r"error\[GTI-S2124\]: (?:" + "|".join(re.escape(ST.TEXTS[i]) for i in STEP_IDS)
    + r"|The procedural macro '[^']*' exceeded the compiler's bounded evaluation limit\.)$")


# Ruled interpreter bugs (coordinator 2026-12-20, the verifier's four
# conditions): a CLOSED list, by exact program name, each with its ruling
# and the exact interpreter failure it excuses (failure, function, block,
# instruction and the error text; steps are not compared under the
# criterion). Native completing over exactly that failure is EXCUSED, never
# "same": the caller must still prove native's value equal to the ordinary
# compiled program's, which must build, run and return (native_gate
# value_check); every other completion over a 3 or 5 blocks. Excused
# programs still go through limits and determinism. rulings.json
# "interpreter_bugs" holds the same list (criterion_test checks they agree).
PROFILE_TEXT = "This operation is outside the procedural constant-execution profile."
R5 = ("Verifier ruling R5 (V11, addendum 2): known-provenance-loan-after-move, the "
      "interpreter's moved-path check reading a Borrow's loan operand after the move")
EXCUSED = {
    "f31_mvref_temp": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 3, "message": PROFILE_TEXT},
    "f32_mvref_named": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 3, "message": PROFILE_TEXT},
    "f33_mvref_two_temp": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 3, "message": PROFILE_TEXT},
    "f34_mvref_two_named": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 3, "message": PROFILE_TEXT},
    "f35_mvref_vector": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 3, "message": PROFILE_TEXT},
    "f36_mvref_noop": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 3, "message": PROFILE_TEXT},
    "rf_nested": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 6, "message": PROFILE_TEXT},
    "rf_nested_mid": {"ruling": R5, "failure": 3, "function": 0, "block": 1, "instruction": 6, "message": PROFILE_TEXT},
}


def excuse(program: str | None, exec_: tuple | None, messages: list[str]) -> str | None:
    """The ruling that excuses this exact interpreter failure of `program`,
    or None."""
    e = EXCUSED.get(program or "")
    if not e or not exec_ or tuple(exec_[1:5]) != (e["failure"], e["function"], e["block"], e["instruction"]):
        return None
    errors = [m for m in messages if "error[" in m]
    if not errors or not errors[0].endswith(f"error[GTI-S2124]: {e['message']}"):
        return None
    return e["ruling"]


def kind(r: dict) -> int | None:
    return r["exec"][1] if r.get("exec") else None


def without_stop(messages: list[str]) -> list[str]:
    return [m for m in messages if STOP_NOTE not in m]


def stop_of(messages: list[str]) -> list[str]:
    return [m for m in messages if STOP_NOTE in m]


# G2 (verifier V58): a worker death or a signal blocks on its own, whatever
# the other engine did: the worker's failure line and its siblings, and
# exit codes of 128 and above or negative (a signal).
FAULT_TEXT = re.compile(
    r"procedural worker for macro '[^']*' failed during|procedural worker\b.*\b(?:terminated|killed|crashed|aborted|died|lost)"
    r"|(?:terminated|killed|stopped) by signal|\bsignal \d+\b|\bSIG[A-Z]{2,6}\b|\babort(?:ed)?\b|\bcrash(?:ed)?\b"
    r"|internal compiler error", re.I)


def fault_text(err: str) -> str | None:
    """The first line of a compile's stderr that reports a worker death, a
    signal, an abort or a crash, or None."""
    return next((x for x in err.splitlines() if not x.startswith("macro-") and FAULT_TEXT.search(x)), None)


def fault(name: str, r: dict) -> str | None:
    """Criterion 3: why a run is not a sound run, or None."""
    if r.get("not_run"):
        return f"{name} not run: {r['not_run']}"
    if r.get("terminated"):
        return f"{name} crashed, was killed or timed out (exit {r.get('rc')})"
    if r.get("rc") is not None and r["rc"] < 0:
        return f"{name} ended by signal {-r['rc']}"
    if r.get("rc") is not None and r["rc"] >= 128:
        return f"{name} exited {r['rc']} (a signal or an abort)"
    if r.get("fault_text"):
        return f"{name} reports a worker death, signal or crash: {r['fault_text'][:200]}"
    return None


def silent(name: str, r: dict) -> str | None:
    """A run that made no macro request and reported no error ran nothing
    (a dead compiler would otherwise compare equal to itself), or None.
    A program rejected before any engine ran carries an error diagnostic."""
    if r.get("exec") is None and not any("error[" in m for m in r.get("messages", [])):
        return f"{name} made no macro request and reported no error (exit {r.get('rc')})"
    return None


def compare(i: dict, n: dict, a: str = "interpreter", b: str = "native",
            improvement: bool = True, program: str | None = None) -> tuple[str, list[str]]:
    """(verdict, why): verdict is "same", "improvement", "excused" (native
    completes over a listed interpreter failure of `program`: the caller
    must prove the value), "known" (equal except a stop position at a
    limit, recorded) or "block". `improvement`
    False (two builds of one engine) never accepts a completion over a
    failure."""
    why = [w for w in (fault(a, i), fault(b, n), silent(a, i), silent(b, n)) if w]
    if why:
        return "block", why
    ki, kn = kind(i), kind(n)
    if ki == kn:
        if i["rc"] != n["rc"]:
            why.append(f"exit codes {a} {i['rc']} {b} {n['rc']}")
        if ki in (0, None) and i.get("mir") != n.get("mir"):
            why.append(f"{a} and {b} emit different MIR (the expansion or its value)")
        if ki == RESOURCE_LIMIT:
            if without_stop(i["messages"]) != without_stop(n["messages"]):
                why.append(f"messages differ at the limit: {a} {without_stop(i['messages'])[:2]} "
                           f"{b} {without_stop(n['messages'])[:2]}")
            if not why and stop_of(i["messages"]) != stop_of(n["messages"]):
                return "known", [f"stop position at the limit: {a} {stop_of(i['messages'])} "
                                 f"{b} {stop_of(n['messages'])}"]
        elif i["messages"] != n["messages"]:
            only_i = [m for m in i["messages"] if m not in n["messages"]][:2]
            only_n = [m for m in n["messages"] if m not in i["messages"]][:2]
            why.append(f"messages differ (failure {ki}): {a} has {only_i}, {b} has {only_n}")
        return ("block", why) if why else ("same", [])
    if ki == 0:
        return "block", [f"{b} fails (failure {kn}) where {a} completes: "
                         f"{without_stop(n['messages'])[:1]}"]
    if kn == 0 and improvement and (ruling := excuse(program, i.get("exec"), i["messages"])):
        return "excused", [f"{b} completes over {a}'s ruled failure {tuple(i['exec'][1:5])}: {ruling}"]
    if kn == 0 and improvement and ki in (1, 2):
        return "improvement", [f"{b} completes where {a} refuses (failure {ki})"]
    if kn == 0:
        return "block", [f"{b} completes where {a} fails with {ki}: a wrong result"]
    return "block", [f"failure kinds {a} {ki} {b} {kn}: {without_stop(i['messages'])[:1]} / "
                     f"{without_stop(n['messages'])[:1]}"]


def limit_clean(r: dict, full: dict, k: int, steps: int) -> tuple[list[str], list[str]]:
    """Criterion 3 at budget k of a program whose full run (`full`) took
    `steps`: the full result itself (always at k >= steps), or a clean
    ResourceLimit. (blocks, notes): anything else blocks; a ResourceLimit
    labelled by a check rather than a step limit is noted; the stop
    position of a limit is not compared."""
    if w := fault(f"native at k={k}", r) or silent(f"native at k={k}", r):
        return [w], []
    if k >= steps:
        verdict, why = compare(full, r, "full budget", f"k={k}", improvement=False)
        if verdict in ("same", "known"):
            return [], []
        return [f"k={k} >= {steps} steps differs from the full run: {why}"], []
    # G1 (verifier V58): below the full run's own steps the only clean
    # result is a ResourceLimit; the full result there means the budget
    # was not enforced.
    if kind(r) != RESOURCE_LIMIT:
        verdict, _ = compare(full, r, "full budget", f"k={k}", improvement=False)
        if verdict in ("same", "known"):
            return [f"k={k} < {steps} steps gives the full result: the budget is not enforced"], []
        return [f"k={k} < {steps} steps: not a ResourceLimit (failure {kind(r)}): "
                f"{without_stop(r['messages'])[:1]}"], []
    errors = [m for m in r["messages"] if "error[" in m]
    pre = []
    if errors and not LIMIT_TEXT.search(errors[0]):
        # Pre-existing front-end errors (verifier ruling on the 08b068ab8
        # limits blocks): a program whose front end also rejects something
        # unrelated to the macro reports that first. The limit diagnostic
        # must then be the first error the full-budget run does not report,
        # and every full-run error must appear, textually equal, at k --
        # except the macro outcome's own errors at the limit's site, which
        # the limit replaces. Programs without such errors are unaffected.
        full_errors = [m for m in full["messages"] if "error[" in m]
        new = [m for m in errors if m not in full_errors]
        pre = [m for m in errors if m in full_errors]
        if pre and new and LIMIT_TEXT.search(new[0]):
            # Verifier ruling (narrowed): at most one full-run error may be
            # missing, and only an error[GTI-S2124] at the limit's own
            # file:line:col (the macro outcome the limit replaces).
            site = new[0].split(": error[", 1)[0]
            missing = [m for m in full_errors if m not in errors]
            if missing and not (len(missing) == 1 and missing[0].startswith(site + ": error[GTI-S2124]: ")):
                return [f"k={k}: a full-run error is missing at the limit: {missing[:2]}"], []
            errors = new
    if not errors or not LIMIT_TEXT.search(errors[0]):
        return [f"k={k}: ResourceLimit without a limit diagnostic: {errors[:1]}"], []
    notes = [f"k={k}: PREEXISTING: limit after the full run's own error(s) "
             + " ".join(sorted({re.search(r"error\[([^\]]+)\]", m).group(1) for m in pre}))] if pre else []
    if not STEP_TEXT.search(errors[0]):
        return [], notes + [f"k={k}: ResourceLimit labelled by its check: {errors[0].split(': ', 2)[-1]}"]
    return [], notes


def determinism_equal(x: dict, y: dict) -> list[str]:
    """Criterion 4: the same rc, user-visible stderr and MIR."""
    # G3 (verifier V58): the whole native execution tuple, steps included,
    # as well as the output bytes.
    why = [f"{f} differs between two native runs: {x.get(f) if f == 'exec' else ''} "
           f"{y.get(f) if f == 'exec' else ''}".rstrip()
           for f in ("rc", "exec", "stderr", "mir", "stdout") if x.get(f) != y.get(f)]
    return why


def engines(ti, tn) -> str:
    """For tools that hold only execution tuples per request (one tuple or a
    list, interpreter `ti` and native `tn`): "equal" when every request has
    the same failure kind (steps and positions ignored), "improvement" when
    native completes a request the interpreter refused with 1 or 2 and the
    rest are equal, "native-fails" when native fails a request the
    interpreter completes, else "kind-diff". The caller still compares
    diagnostics (without_stop at a limit) and output."""
    xs = [ti] if ti and isinstance(ti[0], int) else list(ti or [])
    ys = [tn] if tn and isinstance(tn[0], int) else list(tn or [])
    if len(xs) != len(ys):
        return "kind-diff"
    out = "equal"
    for x, y in zip(xs, ys):
        if x[1] == y[1]:
            continue
        if x[1] == 0:
            return "native-fails"
        if y[1] == 0 and x[1] in (1, 2):
            out = "improvement"
            continue
        return "kind-diff"
    return out


def limited(ti) -> bool:
    xs = [ti] if ti and isinstance(ti[0], int) else list(ti or [])
    return any(x[1] == RESOURCE_LIMIT for x in xs)
