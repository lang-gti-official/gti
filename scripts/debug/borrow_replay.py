"""Exact review records for generated RFC 0021 comparisons.

`rust_borrow_decisions.json` has the reviewed differences from Rust.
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


STRICT_NATIVE_CODES = {"unsupported": "GTI-S2145", "relation-missing": "GTI-S2127",
    "callable-for-one-lifetime": "GTI-S2127",
    "lifetime-too-short": "GTI-S2045", "not-static": "GTI-S2045",
    **{kind: "GTI-S2017" for kind in ("borrowed-while-mutably-borrowed", "written-while-borrowed",
       "moved-while-borrowed", "destroyed-while-borrowed", "mutably-borrowed-while-borrowed", "conflict")}}

def program_name(key: str) -> str:
    # The compiler includes the module name in persistent instance identities.
    # Re-run in a new directory with the same generated module name.
    return key.replace("/", "-")


def primary_sites(record: dict, side: str) -> list | None:
    """One complete primary per error, even when several have the same code."""
    verdict = record.get(side) or {}
    sites = verdict.get("rejection_sites")
    codes = verdict.get("primary_codes")
    if (not sites or not isinstance(sites, list) or not isinstance(codes, list)
            or len(sites) != len(codes) or sorted(set(codes)) != verdict.get("codes")):
        return None

    def bound(file):
        if not isinstance(file, dict):
            return False
        name, checksum = file.get("source"), file.get("sha256")
        if not isinstance(checksum, str) or not re.fullmatch("[0-9a-f]{64}", checksum):
            return False
        if name == "entry":
            return checksum == record.get("rust_sha256" if side == "rust" else "gti_sha256")
        return side != "rust" and isinstance(name, str) and name.startswith("stdlib/") and ".." not in Path(name).parts

    observed = []
    for code, site in zip(codes, sites):
        if (not isinstance(site, dict) or not bound(site.get("file")) or
                not all(type(site.get(k)) is int and site[k] > 0 for k in ("line", "column"))):
            return None
        if side == "new":
            identity = site.get("identity")
            if (not isinstance(identity, dict) or not bound(identity.get("declaration")) or
                    not identity.get("instance") or type(identity.get("offset")) is not int or
                    identity["offset"] < 0 or identity.get("constant") not in ("yes", "no") or
                    not re.fullmatch(r"\d+ \d+", identity.get("body") or "") or
                    code != site.get("kind") or code not in STRICT_NATIVE_CODES or code == "unsupported"):
                return None
            code = STRICT_NATIVE_CODES[code]
        elif site.get("code") != code:
            return None
        observed.append((site["file"]["source"], site["file"]["sha256"], site["line"], site["column"], code))
    return sorted(observed)


def rejection_problems(record: dict) -> list[str]:
    compared = {}
    problems = []
    for side, label in (("gti", "previous"), ("new", "candidate"), ("rust", "rust")):
        if (record.get(side) or {}).get("kind") == "reject":
            compared[side] = primary_sites(record, side)
            if not compared[side]:
                problems.append(f"{label}:missing_rejection_sites")
    if compared.get("gti") and compared.get("new") and compared["gti"] != compared["new"]:
        problems.append("rejection_placement_requires_exact_review")
    return problems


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
    pending = (set(tags) - {"completed_exact_comparison"}) | set(rejection_problems(record))
    runs = {side: {level: (run.get("build_status"), run.get("run_status"))
                   for level, run in levels.items()} for side, levels in record.get("execution", {}).items()}
    judgments = {side: {k: v for k, v in (record.get(side) or {}).items() if k not in ("message", "status")}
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


def load_decisions(path: Path) -> dict[str, dict]:
    """Reviewed language decisions are exact, separate from progress exemptions."""
    entries = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(entries, list):
        raise ValueError("decisions must be a list of exact reviewed cases")
    found = {}
    fields = {"key", "gti_sha256", "rust_sha256", "outcomes", "rationale", "review"}
    for entry in entries:
        if set(entry) - {"compatibility_review"} != fields or not entry["key"] or entry["key"] in found:
            raise ValueError("malformed or repeated reviewed decision")
        if any(not re.fullmatch(r"[0-9a-f]{64}", entry[field]) for field in ("gti_sha256", "rust_sha256")):
            raise ValueError("reviewed decision requires exact source hashes")
        if entry["outcomes"] not in ({"gti": "accept", "rust": "reject"}, {"gti": "reject", "rust": "accept"}):
            raise ValueError("reviewed decisions cannot excuse unknown or equal outcomes")
        if not entry["rationale"].strip() or not entry["review"].strip():
            raise ValueError("reviewed decision requires a written rationale and review reference")
        found[entry["key"]] = entry
    return found


def decision_matches(result: dict, decision: dict, gti: str, rust: str | None) -> bool:
    if rust is None or result.get("elsewhere") or result.get("accepted_wrong"):
        return False
    actual = {"gti": result["new"]["kind"], "rust": result["rust"]["kind"]}
    return (actual == decision["outcomes"] and result["key"] == decision["key"]
            and hashlib.sha256(gti.encode("utf-8")).hexdigest() == decision["gti_sha256"]
            and hashlib.sha256(rust.encode("utf-8")).hexdigest() == decision["rust_sha256"])
