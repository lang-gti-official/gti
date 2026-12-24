#!/usr/bin/env python3
"""Shards of the final charge sweep (coordinator ruling, 2026-12-18).

The final charge part compares every program at every budget, about
290,000 points: far more than one 45-minute part. A plan splits it into
shards of at most `shard_points` points, each its own capped run.
Programs are taken by cost: a program larger than one shard gets shards
of its own, split by budget range; the rest are packed first-fit
decreasing. Shards are listed most expensive first.

A plan entry is [lo, hi, last]: the budgets lo..hi of that program, and
whether this shard does the program's once-only work (the unlimited
comparison, the ruling check). A program with no budget to sweep (no
request, refused before any engine) is [0, 0, true] in one shard.

`cover` is the proof that the shards together are the whole sweep: the
plan names every program, its ranges cover 1..steps+1 exactly once, every
shard has exactly one clean report from the plan's compiler, every report
measured the plan's step count and ran the plan's policy, and the budgets
the reports compared are exactly the planned ones, each once.

The policy is per program: "full" (every budget) or "windowed" with its
parameters, and only the five SAMPLED programs may be windowed (owner
decision 2026-12-18, see SAMPLED below). A missing, overlapping or extra
range, budget, shard or report blocks."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path

# OWNER DECISION 2026-12-18 (prioritising time, relayed by the
# coordinator): the final charge and ibasecharge sample the five most
# expensive programs by measured step count; every other program keeps
# every budget. The names and the parameters are fixed here and nowhere
# else; a plan that windows any other program, leaves one of these five
# full, uses other parameters, or whose five largest programs are not
# these five, is not the whole sweep and blocks.
SAMPLED = ("text_append_grow", "text_copy", "pw_realloc_assign", "text_compare", "text")
SAMPLE = {"head": 600, "tail": 600, "stride": 13, "window": 284, "windows": 2}
DECISION = "owner decision 2026-12-18 (prioritising time)"


def policy_for(name: str) -> dict:
    return dict(SAMPLE, kind="windowed") if name in SAMPLED else {"kind": "full"}


def sampled_ks(steps: int, head: int, tail: int, stride: int, window: int,
               windows: int) -> list[int]:
    """Every budget in the first `head` and the last `tail`, every
    `stride`-th budget in between, and `windows` contiguous windows of
    `window` budgets at 1/(windows+1), 2/(windows+1)... of the way."""
    n = steps + 1
    if n <= head + tail:
        return list(range(1, n + 1))
    ks = set(range(1, head + 1)) | set(range(n - tail + 1, n + 1))
    ks |= set(range(head + stride, n - tail + 1, stride))
    for j in range(1, windows + 1):
        start = max(head + 1, min(n * j // (windows + 1) - window // 2, n - tail - window + 1))
        ks |= set(range(start, start + window))
    return sorted(ks)


def planned_ks(name: str, steps: int | None, policy: dict) -> list[int]:
    """The budgets the whole sweep compares for one program under its policy."""
    if not steps:
        return []
    if policy.get("kind") == "windowed":
        return sampled_ks(steps, *(policy[k] for k in ("head", "tail", "stride", "window", "windows")))
    return list(range(1, steps + 2))


def file_sha(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def points(steps: int | None) -> int:
    return steps + 1 if steps else 0


def make_plan(steps: dict[str, int | None], shard_points: int,
              policy: dict[str, dict] | None = None) -> list[dict]:
    """Shards (name -> [lo, hi, last]) of at most shard_points planned
    budgets. Ranges always partition 1..steps+1; a windowed program's
    shard runs only its planned budgets inside its range."""
    if shard_points < 1:
        raise ValueError("shard_points must be at least 1")
    policy = policy or {n: {"kind": "full"} for n in steps}
    ks = {n: planned_ks(n, steps[n], policy[n]) for n in steps}
    order = sorted(steps, key=lambda n: (-len(ks[n]), n))
    shards: list[tuple[int, dict]] = []
    packed: list[list] = []          # [load, {name: entry}]
    for name in order:
        p, end = len(ks[name]), points(steps[name])
        if p > shard_points:
            parts = -(-p // shard_points)
            size = -(-p // parts)
            lo = 1
            for c in range(0, p, size):
                chunk = ks[name][c:c + size]
                hi = end if c + size >= p else chunk[-1]
                shards.append((len(chunk), {name: [lo, hi, hi == end]}))
                lo = hi + 1
            continue
        entry = [1, end, True] if p else [0, 0, True]
        load = max(p, 1)
        for b in packed:
            if b[0] + load <= shard_points:
                b[0] += load
                b[1][name] = entry
                break
        else:
            packed.append([load, {name: entry}])
    shards += [(b[0], b[1]) for b in packed]
    shards.sort(key=lambda s: (-s[0], sorted(s[1])))
    return [s[1] for s in shards]


def check_plan(plan: dict, programs) -> list[str]:
    """Why the plan is not the whole sweep exactly once ([] when it is)."""
    why = []
    steps = plan.get("steps", {})
    shards = plan.get("shards", [])
    pol = plan.get("policy", {})
    for name in sorted(set(steps) | set(pol)):
        if pol.get(name) != policy_for(name):
            why.append(f"{name}: policy {pol.get(name)} is not the tool's {policy_for(name)} "
                       f"(only {', '.join(SAMPLED)} are sampled, {DECISION})")
    measured = [n for n in sorted(steps, key=lambda n: (-points(steps[n]), n))][:len(SAMPLED)]
    if steps and set(measured) != set(SAMPLED):
        why.append(f"the {len(SAMPLED)} programs with the most steps are {measured}, "
                   f"not the sampled {list(SAMPLED)}: the policy needs a new decision")
    if set(steps) != set(programs):
        missing = sorted(set(programs) - set(steps))
        extra = sorted(set(steps) - set(programs))
        why.append(f"plan programs differ from the sweep's: missing {missing[:5]} extra {extra[:5]}")
    ranges: dict[str, list] = {}
    for i, sh in enumerate(shards):
        if not sh:
            why.append(f"shard {i} is empty")
        for name, e in sh.items():
            ranges.setdefault(name, []).append((e[0], e[1], bool(e[2]), i))
    for name in sorted(set(steps) | set(ranges)):
        rs = sorted(ranges.get(name, []))
        p = points(steps.get(name))
        if not rs:
            why.append(f"{name}: in no shard")
            continue
        if sum(1 for r in rs if r[2]) != 1:
            why.append(f"{name}: {sum(1 for r in rs if r[2])} shards do its once-only work (want 1)")
        if p == 0:
            if [(r[0], r[1]) for r in rs] != [(0, 0)]:
                why.append(f"{name}: no budgets, but ranges {[(r[0], r[1]) for r in rs]}")
            continue
        at = 1
        for lo, hi, last, i in rs:
            if lo != at or hi < lo:
                why.append(f"{name}: range {lo}..{hi} (shard {i}) does not start at {at}: "
                           f"{'overlap' if lo < at else 'gap'}")
            at = max(at, hi + 1)
            if last and hi != p:
                why.append(f"{name}: once-only work in shard {i}, whose range ends at {hi}, not {p}")
        if at != p + 1:
            why.append(f"{name}: ranges end at {at - 1}, not {p}")
    return why


def statement(plan: dict) -> list[str]:
    """The sampling, stated as a fact for every summary."""
    out = []
    for name in SAMPLED:
        st = plan["steps"].get(name)
        n = len(planned_ks(name, st, plan["policy"][name]))
        out.append(f"{name}: SAMPLED under the {DECISION}: {n} of {points(st)} budgets "
                   f"(every budget in the first {SAMPLE['head']} and last {SAMPLE['tail']}, "
                   f"every {SAMPLE['stride']}th between, {SAMPLE['windows']} windows of "
                   f"{SAMPLE['window']} at 1/3 and 2/3)")
    return out


def cover(plan_path: Path, dirs: list[Path], programs, interpreter_only: bool = False,
          trace_seed: int | None = None) -> list[str]:
    """Why the shard reports in dirs are not the whole sweep exactly once."""
    plan = json.loads(plan_path.read_text())
    why = check_plan(plan, programs)
    psha = file_sha(plan_path)
    seen: dict[int, Path] = {}
    got: dict[str, list[int]] = {}
    for d in dirs:
        meta_f, rep_f = d / "shard.json", d / "report.json"
        if not meta_f.exists() or not rep_f.exists():
            why.append(f"{d}: no shard.json or report.json")
            continue
        meta = json.loads(meta_f.read_text())
        rep = json.loads(rep_f.read_text())
        i = meta.get("shard")
        if meta.get("plan_sha256") != psha:
            why.append(f"{d}: report of another plan")
            continue
        if not isinstance(i, int) or not 0 <= i < len(plan["shards"]):
            why.append(f"{d}: shard {i!r} is not in the plan")
            continue
        if i in seen:
            why.append(f"shard {i}: two reports ({seen[i]}, {d})")
            continue
        seen[i] = d
        if meta.get("gti_sha256") != plan.get("gti_sha256"):
            why.append(f"shard {i}: run by another compiler than the plan's")
        if not meta.get("clean"):
            why.append(f"shard {i}: did not pass")
        sel = plan["shards"][i]
        if set(rep) != set(sel):
            why.append(f"shard {i}: reports {sorted(set(rep) ^ set(sel))[:5]} against its plan")
        for name, e in sel.items():
            r = rep.get(name)
            if r is None:
                continue
            st = plan["steps"].get(name)
            if st and r.get("steps") != st:
                why.append(f"{name}: shard {i} measured {r.get('steps')} steps, the plan {st}")
            tr = r.get("trace")
            if trace_seed is not None and st:
                # Owner decision 2026-12-18: every program's interpreter
                # lane derived from its trace, checked by the seeded sample.
                if not tr or tr.get("invalid") or tr.get("seed") != trace_seed \
                        or (tr.get("gti_sha256") != plan.get("gti_sha256") and not interpreter_only) \
                        or tr.get("gti_sha256") != meta.get("gti_sha256") or not tr.get("program_sha256"):
                    why.append(f"{name}: shard {i}: no valid trace lane with seed {trace_seed} "
                               f"({'none' if not tr else (tr.get('invalid') or ['seed ' + str(tr.get('seed'))])[:1]})")
            if interpreter_only and tr:
                ks = [int(k) for k in tr.get("derived", {})]
            else:
                ks = ([int(k) for k in r.get("budgets", {})] if interpreter_only
                      else list(r.get("ks", [])))
            if r.get("policy") != plan["policy"].get(name):
                why.append(f"{name}: shard {i} ran policy {r.get('policy')}, the plan {plan['policy'].get(name)}")
            if any(not e[0] <= k <= e[1] for k in ks):
                why.append(f"{name}: shard {i} compared budgets outside {e[0]}..{e[1]}")
            got.setdefault(name, []).extend(ks)
    for i in range(len(plan.get("shards", []))):
        if i not in seen:
            why.append(f"shard {i}: no report")
    for name, st in sorted(plan.get("steps", {}).items()):
        want = planned_ks(name, st, plan.get("policy", {}).get(name, {}))
        have = sorted(got.get(name, []))
        if have != want:
            dup = sorted({k for k in have if have.count(k) > 1})
            miss = sorted(set(want) - set(have))
            extra = sorted(set(have) - set(want))
            why.append(f"{name}: budgets compared != expected (missing {miss[:5]}, "
                       f"twice {dup[:5]}, unexpected {extra[:5]})")
    return why
