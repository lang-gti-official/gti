"""Exact review records for generated RFC 0021 comparisons.

The Rust language decisions and compatibility approvals belong to borrow_gate.
A replay review only explains observations that have complete evidence.
"""
import hashlib
import json
import platform
import re
from pathlib import Path

LEVELS = ("O0", "O3")
REVIEWABLE = {"structural_approximation_requires_audit", "old_new_difference_requires_audit",
              "rejection_placement_requires_exact_review", "candidate:execution_requires_result_oracle",
              "previous:execution_requires_result_oracle"}


def digest(value: object) -> str:
    data = json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)
    return hashlib.sha256(data.encode()).hexdigest()


def inputs(previous, candidate, library, new_library, rust_verdicts) -> dict:
    """Both compilers, both stdlibs, the Rust inventory and the comparison tools."""
    def file(path):
        return hashlib.sha256(Path(path).read_bytes()).hexdigest()

    def tree(directory, pattern):
        root = Path(directory)
        entries = {str(p.relative_to(root)): file(p) for p in sorted(root.rglob(pattern)) if p.is_file()}
        if not entries:
            raise ValueError(f"no {pattern} files in {root}")
        return digest(entries)

    return {"schema": 1, "system": platform.system(), "machine": platform.machine(),
            "previous": file(previous), "candidate": file(candidate),
            "library": tree(library, "*.gti"), "new_library": tree(new_library, "*.gti"),
            "rust_verdicts": file(rust_verdicts), "tools": tree(Path(__file__).parent, "*.py")}


def load_reviews(path: Path | None) -> dict:
    if path is None:
        return {}
    entries = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(entries, list):
        raise ValueError("replay reviews must be a list")
    seen = {}
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) != {"key", "evidence_sha256", "reasons", "review", "expected_exit"}:
            raise ValueError("invalid replay review fields")
        key, reasons = entry["key"], entry["reasons"]
        if (not isinstance(key, str) or not key or key in seen or
                not isinstance(entry["evidence_sha256"], str) or
                not re.fullmatch("[0-9a-f]{64}", entry["evidence_sha256"]) or
                not isinstance(reasons, dict) or not reasons or not set(reasons) <= REVIEWABLE or
                not all(isinstance(v, str) and v.strip() for v in [entry["review"], *reasons.values()])):
            raise ValueError("duplicate or incomplete replay review")
        oracle = entry["expected_exit"]
        if any(k.endswith(":execution_requires_result_oracle") for k in reasons):
            if type(oracle) is not int or not 1 <= oracle <= 125:
                raise ValueError("review needs a normal, nonzero expected exit value")
        elif oracle is not None:
            raise ValueError("unexpected result oracle")
        seen[key] = entry
    return seen


def execution_problems(record: dict) -> list[str]:
    tags = set()
    values = set()
    for label, side in (("previous", "gti"), ("candidate", "new")):
        if (record.get(side) or {}).get("kind") != "accept":
            continue
        runs = record.get("execution", {}).get(label, {})
        for level in LEVELS:
            run = runs.get(level, {})
            status = run.get("run_status")
            if type(run.get("build_status")) is not int or run["build_status"] != 0:
                tags.add(f"{label}:execution_build_failed_or_missing")
            elif type(status) is not int or not 0 <= status <= 125:
                tags.add(f"{label}:execution_did_not_exit_normally")
            else:
                values.add(status)
                if status:
                    tags.add(f"{label}:execution_requires_result_oracle")
    if len(values) > 1:
        tags.add("execution_results_disagree")
    return sorted(tags)


def assess(record: dict, context: dict, tags: list[str], review: dict | None) -> dict:
    """Bind each review to the exact sources, verdicts, sites and executions.

    Volatile stderr (including scratch paths and timings) is excluded from the
    digest. The comparison retains it for investigation.
    """
    pending = set(tags) - {"completed_exact_comparison"}
    runs = {side: {level: (run.get("build_status"), run.get("run_status"))
                   for level, run in levels.items()} for side, levels in record.get("execution", {}).items()}
    judgments = {side: {k: v for k, v in (record.get(side) or {}).items() if k != "message"}
                 for side in ("gti", "new", "rust")}
    payload = {k: record.get(k) for k in ("key", "gti_sha256", "rust_sha256", "executed_sha256",
                                         "approximate", "elsewhere", "agreed_place", "not_compared",
                                         "second_fault", "accepted_wrong")}
    stamp = digest([context, payload, judgments, runs, sorted(pending)])
    accepted = None
    if review:
        valid = (context and review["key"] == record["key"] and review["evidence_sha256"] == stamp
                 and set(review["reasons"]) == pending and pending <= REVIEWABLE
                 and not record.get("accepted_wrong") and not record.get("second_fault")
                 and not record.get("not_compared")
                 and all(re.fullmatch("[0-9a-f]{64}", payload[field] or "") for field in
                         ("gti_sha256", "rust_sha256", "executed_sha256")))
        for side in ("gti", "new", "rust"):
            verdict = judgments[side]
            valid = valid and (verdict.get("kind") == "accept" or
                               (verdict.get("kind") == "reject" and verdict.get("codes")
                                and verdict.get("rejection_sites")))
        for side, label in (("gti", "previous"), ("new", "candidate")):
            if judgments[side].get("kind") == "accept":
                valid = valid and all(runs.get(label, {}).get(level) == (0, review["expected_exit"] or 0)
                                      for level in LEVELS)
        if valid:
            accepted = review
            pending.clear()
        else:
            pending.add("stale_or_inapplicable_replay_review")
    return {"evidence_sha256": stamp, "review": accepted, "unresolved": sorted(pending)}
