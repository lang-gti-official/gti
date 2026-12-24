"""The interpreter's per-step trace, and the results derived from it.

Owner decision 2026-12-18 (options 2 and 3, relayed by the coordinator):
the final charge derives its interpreter lane from ONE recorded run per
program, and ibasecharge compares one recorded run of each build step by
step. Real interpreter runs check the derivation, and any disagreement
blocks the whole part as "trace derivation invalid".

The trace (GTI_TRACE_MACRO_STEPS=1, main PR 1149 by D):

  macro-step-begin eval=<n> name=<function|constructor>:<id>[#<declared>] limit=<L>
  macro-step eval=<n> [request=<r>] before=<b> amount=<a> steps=<S> failure=<F> function=<Fn> block=<B> instruction=<I> [message=<m>]
  macro-step-end eval=<n> steps=<S> failure=<F> function=<Fn> block=<B> instruction=<I> [message=<m>]

One block per constant evaluation that charges a step, written whole when
the evaluation finishes. `limit` is the evaluation's own step limit: the
--constexpr-steps budget less what the compile spent before it. Each step
line is one charge (zero-amount charges are not written): `before` steps
were spent before it, it charges `amount`, and (S, F, Fn, B, I, m) is what
the evaluation reports if this charge is the first to overrun its limit.
A procedural request's lines carry request= (0 on main).

Derivation at a budget G, from one run at the build's default budget D:
evaluation i gets the limit limit_i - (D - G). If an evaluation other than
the macro's fails at that limit, the point is not derived (it is run for
real). The macro's evaluation fails at the first charge with
before + amount > its limit, or ends with its end tuple.
"""

from __future__ import annotations

import hashlib
import math
import random
import re
from pathlib import Path

ENV = "GTI_TRACE_MACRO_STEPS"
INVALID = "trace derivation invalid"

_FIELDS = re.compile(r"(\w+)=(\S+)")
_LINE = re.compile(r"^macro-step(-begin|-end)? (.*)$", re.M)
_TUPLE = ("steps", "failure", "function", "block", "instruction")


def _kv(text: str) -> dict[str, str]:
    return dict(_FIELDS.findall(text))


def _msg(f: dict) -> str | None:
    return f.get("message")


# PR 1149 (45b6ae678), kTraceMessages in mir_constant_evaluator.cpp: the
# message id each charge and end line names, and the detail it stands for.
# An end line's id is looked up from the detail the evaluation returned, so
# "unlisted" means a message this table does not know: it blocks.
TEXTS = {
    "none": "",
    "bounded-limit": "",
    "mir-steps": "Constant MIR execution-step limit exceeded.",
    "procedural-steps": "Procedural constexpr-steps limit exceeded.",
    "argument-exact": "Constant argument does not have the exact parameter type.",
    "receiver-exact": "The constant receiver does not retain an exact live value.",
    "intrinsic-argument": "Invalid procedural intrinsic argument type.",
    "persistent-input": "A constant request requires a persistent input.",
    "published-address": "A published constexpr address must refer to immutable constexpr "
                         "program storage.",
    # PR 1149 follow-up 9b7bb72de; outside-profile appears on end lines only.
    "destruction-body": "Constant destruction requires an available source body.",
    "outside-profile": "This operation is outside the procedural constant-execution profile.",
}
# Failures 1 (unsupported expression) and 2 (unsupported type) print their
# detail after this prefix (9b7bb72de).
PROFILE_PREFIX = "This constexpr call requires the verified MIR execution profile. "
CODE = "GTI-S2124"
RESOURCE_LIMIT = 4


def render(msg: str | None, failure: int, macro: str) -> list[str] | None:
    """The first error a procedural macro's request reports for a failure
    with message id `msg`, as charge_sweep reads it ("<code>: <text>"): the
    detail verbatim (after PROFILE_PREFIX for failures 1 and 2, even when empty), an empty detail as the bounded-limit text, and nothing
    when the request completes. An empty detail is the bounded-limit text
    for the step limit (failure 4), PROFILE_PREFIX alone for failures 1 and
    2, and the generic one for any other failure (measured on the PR 1149
    build: dd_mem_add1, pv_v_reform). None when
    the id renders no known text."""
    if failure == 0:
        return []
    if msg not in TEXTS or msg == "none":
        return None
    if TEXTS[msg] or failure in (1, 2):
        # Failures 1 and 2 print the prefix before the detail even when the
        # detail is empty (semantic_constexpr.cpp, the procedural failure's
        # `"This constexpr call requires ... profile. " + result.detail`,
        # checked on H caaeb86bc: ap_pk_ctor, v55_unst_vr_now,
        # v55_unst_p_pnull_refv, v56_mv_m6_deep3_agg end with failure 2 and
        # an empty detail).
        text = (PROFILE_PREFIX if failure in (1, 2) else "") + TEXTS[msg]
    else:
        text = (f"The procedural macro '{macro}' exceeded the compiler's bounded evaluation limit."
                if failure == RESOURCE_LIMIT else
                f"The procedural macro '{macro}' could not be evaluated during compilation.")
    return [f"{CODE}: {text}"]


def evaluations(stderr: str) -> tuple[list[dict], list[str]]:
    """Every traced evaluation, in the order written, and why the trace is
    malformed."""
    evs: list[dict] = []
    why: list[str] = []
    cur: dict | None = None
    for kind, rest in _LINE.findall(stderr):
        f = _kv(rest)
        try:
            if kind == "-begin":
                if cur is not None:
                    why.append(f"eval {cur['eval']}: another begins before it ends")
                cur = {"eval": int(f["eval"]), "name": f["name"], "limit": int(f["limit"]),
                       "steps": [], "end": None, "message": None, "procedural": False}
                evs.append(cur)
            elif kind == "-end":
                if cur is None or int(f["eval"]) != cur["eval"]:
                    why.append(f"end of eval {f.get('eval')} with no begin")
                    continue
                cur["end"] = tuple(int(f[x]) for x in _TUPLE)
                cur["message"] = _msg(f)
                cur = None
            else:
                if cur is None or int(f["eval"]) != cur["eval"]:
                    why.append(f"step of eval {f.get('eval')} outside its evaluation")
                    continue
                cur["procedural"] |= "request" in f
                cur["steps"].append((int(f["before"]), int(f["amount"]),
                                     tuple(int(f[x]) for x in _TUPLE), _msg(f)))
        except (KeyError, ValueError) as e:
            why.append(f"malformed trace line ({e}): macro-step{kind} {rest[:120]}")
    if cur is not None:
        why.append(f"eval {cur['eval']}: no end line")
    return evs, why


def select_macro(evs: list[dict], macro: str) -> tuple[dict | None, str | None]:
    """The macro's evaluation. By its declared name when the trace prints one
    (name=function:<id>#<declared>); otherwise by position: the one
    evaluation whose charges belong to a procedural request (request=)."""
    named = [e for e in evs if "#" in e["name"]]
    if named:
        mine = [e for e in evs if e["name"].rpartition("#")[2] == macro]
        rule = f"declared name {macro}"
    else:
        mine = [e for e in evs if e["procedural"]]
        rule = "the one procedural evaluation"
    if len(mine) != 1:
        return None, f"{len(mine)} evaluations match {rule}"
    return mine[0], None


def macro_evaluation(stderr: str, macro: str, complete: bool = True,
                     messages: bool = True) -> tuple[dict | None, list[dict], list[str]]:
    """The macro's traced evaluation, every evaluation, and why the trace is
    not usable: none, no macro evaluation, malformed or incomplete (with
    complete=False, a run at a limit read for its end and limit only)."""
    evs, why = evaluations(stderr)
    if not evs:
        return None, [], [f"no step trace ({ENV}) in the run"]
    ev, w = select_macro(evs, macro)
    if w:
        return None, evs, why + [w]
    if complete:
        for e in evs:
            why += [f"eval {e['eval']} ({e['name']}): {x}" for x in check(e, messages)]
    elif ev["end"] is None:
        why.append("no end tuple")
    elif messages and ev["message"] is None:
        why.append("the end line carries no message id")
    return (ev if not why else None), evs, why


def check(ev: dict, messages: bool = True) -> list[str]:
    """A trace is complete and consistent: charges follow each other from
    0, each would report steps `before` or `before + 1`, each and the end
    carry a message id, and the end has spent what the charges add up to."""
    why, at = [], 0
    for j, (before, amount, tup, msg) in enumerate(ev["steps"]):
        if before != at:
            why.append(f"charge {j} starts at {before}, the charges before it end at {at}")
            break
        if amount <= 0:
            why.append(f"charge {j} has amount {amount}")
            break
        if tup[0] not in (before, before + 1):
            why.append(f"charge {j} would report steps {tup[0]} from before={before}")
            break
        if messages and msg is None:
            why.append(f"charge {j} carries no message id")
            break
        at = before + amount
    end = ev["end"]
    if end is None:
        why.append("no end tuple")
    elif end[0] != at:
        why.append(f"ends at steps {end[0]}, the charges add up to {at}")
    elif messages and ev["message"] is None:
        why.append("the end line carries no message id")
    return why


def overrun(ev: dict, limit: int):
    """The first charge of ev that overruns `limit`, or None."""
    for before, amount, tup, msg in ev["steps"]:
        if before + amount > limit:
            return before, amount, tup, msg
    return None


def derive(ev: dict, limit: int) -> tuple[tuple, int | None, str]:
    """The macro evaluation's result at its own `limit`: (tuple, message
    id, class), class "step" for a failed per-step check (reports
    before + 1), "bulk" for a failed bulk charge (reports before), "end"
    when no charge fails."""
    c = overrun(ev, limit)
    if c is None:
        return ev["end"], ev["message"], "end"
    before, _, tup, msg = c
    return tup, msg, ("step" if tup[0] == before + 1 else "bulk")


def limit_at(ev: dict, default: int, budget: int) -> int:
    """An evaluation's limit at --constexpr-steps `budget`, from its limit
    in the run at the build's default."""
    return ev["limit"] - (default - budget)


def others_failing(evs: list[dict], macro: dict, default: int, budget: int) -> list[int]:
    """The evaluations other than the macro's that fail at `budget`: such a
    point is not derived but run for real."""
    return [e["eval"] for e in evs if e is not macro
            and (limit_at(e, default, budget) < 0
                 or overrun(e, limit_at(e, default, budget)) is not None)]


def sample(name: str, ks: list[int], seed: int, share: float = 0.05) -> list[int]:
    """A random `share` of a program's planned budgets (seeded per program),
    and always the first and the last."""
    if not ks:
        return []
    rng = random.Random(f"{seed}:{name}")
    n = min(len(ks), math.ceil(share * len(ks)))
    return sorted(set(rng.sample(ks, n)) | {ks[0], ks[-1]})


def first_of_each_outcome(results: dict[int, tuple]) -> list[int]:
    """The first budget of each distinct (failure, message id) the trace
    predicts, so every derived outcome has a real run beside it."""
    seen: dict[tuple, int] = {}
    for k in sorted(results):
        tup, msg = results[k][0], results[k][1]
        seen.setdefault((tup[1], msg), k)
    return sorted(seen.values())


def program_sha(where: Path) -> str:
    """The program's bytes: every source file of its directory, by name."""
    h = hashlib.sha256()
    for f in sorted(where.glob("*.gti")):
        h.update(f.name.encode() + b"\0" + f.read_bytes() + b"\0")
    return h.hexdigest()


def part_seed(head: str, plan_sha: str) -> int:
    """The real-run sample's seed, fixed before the run by the head commit
    and the plan (coordinator, 2026-12-18): it cannot be chosen afterwards."""
    return int(hashlib.sha256(f"{head}:{plan_sha}".encode()).hexdigest()[:8], 16)


def programs_digest(shas: dict[str, str]) -> str:
    """One hash over every program's bytes hash, by program name."""
    return hashlib.sha256("".join(f"{n}={shas[n]}\n" for n in sorted(shas)).encode()).hexdigest()
