#!/usr/bin/env python3
"""Audit native macro reuse across independent direct-source compilations.

Pass one or more paths to GTI entry files. Each is run from its directory.
Use a fresh output directory. `--resident on|off` selects GTI_MACRO_RESIDENT
for the native runs (off: one fresh worker per request; on: a key's first
request in a process reads the store or compiles, and later ones in that
process reuse the resident image). The replay-disabled admission pass and the
cold/warm pair have separate private namespaces. The interpreter and disabled
native runs also bypass storage. No test programs are executed by this script.
"""
import argparse
import hashlib
import json
import os
import pwd
import re
import secrets
import shutil
import subprocess
from collections import Counter
from pathlib import Path

MODES = ("admission", "interpreter", "cold", "warm", "disabled")
COUNTS = ("compilations", "links", "loads", "executions")
DIGEST = re.compile("[0-9a-f]{64}")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def trace(text, mode):
    """Join all lifecycle records by request, including repeated producers."""
    native = mode != "interpreter"
    engine = "aot" if native else "interpreter"
    events = {}
    order = []
    runs = []
    sites = []
    for line in text.splitlines():
        if not line.startswith("macro-"):
            continue
        tag = line.split()[0][6:]
        require(tag not in ("orc", "jit"), line)
        fields = dict(re.findall(r"([\w_]+)=(\S+)", line))
        if tag == "run":
            runs.append((line.split()[1], fields["steps"]))
        if tag == "execution":
            sites.append(fields)
        if tag not in ("proof", "request", "library-key", "worker", "native",
                       "library", "replay", "outcome"):
            continue
        rid = fields["request"]
        record = events.setdefault(rid, {})
        require(tag not in record, f"duplicate {rid} {tag}")
        record[tag] = fields
        if tag == "request":
            order.append(rid)
        if tag == "outcome":
            # The legacy execution tuple has no ID. Reject ambiguous traces.
            require(len(sites) == 1, f"ambiguous site for {rid}")
            record["site"] = sites.pop()
    require(len(order) == len(events) and not sites, "orphan records")
    require(runs == ([] if native else [
        (events[i]["request"]["producer"], events[i]["outcome"]["steps"])
        for i in order]), "unexpected interpreter use or missing run")
    rows = []
    for rid in order:
        rec = events[rid]
        require({"request", "outcome", "site"} <= rec.keys(), f"incomplete request {rid}")
        q, end, site = rec["request"], rec["outcome"], rec["site"]
        producer = q["producer"]
        require(DIGEST.fullmatch(producer) and end["producer"] == producer
                and q["engine"] == site["engine"] == engine
                and all(site[k] == end[k] for k in ("steps", "failure")), rid)
        row = dict(request=rid, producer=producer, name=q["name"],
                   depth=q["depth"], budget=q["steps"], sealed=end["sealed"],
                   site=[site[k] for k in ("steps", "failure", "function",
                                           "block", "instruction")])
        expected = {"request", "outcome", "site"}
        if native:
            expected.update(("proof", "library-key"))
            require(expected <= rec.keys(), f"missing proof or library key {rid}")
            key = rec["library-key"]
            require(key["producer"] == producer and DIGEST.fullmatch(key["key"]), rid)
            replay = "replay" in rec
            proof = rec["proof"]
            row.update(key=key["key"], staged=int(proof["staged"]),
                       proof=proof["state"], replays=int(replay))
            require(row["staged"] == int(row["proof"] not in ("hit", "memory")), rid)
            if replay:
                expected.add("replay")
                counts = rec["replay"]
                require(mode in ("warm", "cold") and counts["engine"] == engine
                        and counts["steps"] == end["steps"], rid)
            else:
                expected.update(("worker", "library", "native"))
                require(expected <= rec.keys(), f"missing native execution {rid}")
                counts = rec["library"]
                require(counts["key"] == key["key"] and
                        f"_{producer}_" in rec["worker"]["entry"] and
                        rec["native"]["calls"] == "1" and
                        rec["native"]["steps"] == end["steps"], rid)
                row.update(state=counts["state"], published=int(counts["published"]),
                           hits=int(counts.get("resident_hits", 0)),
                           resident=counts.get("mode", "off"))
            row.update({k: int(counts[k]) for k in COUNTS})
        require(set(rec) == expected, f"{rid}: inconsistent records {set(rec) ^ expected}")
        rows.append(row)
    return rows


def verify(rows, mode, seen, resident="off"):
    """`rows` are one compiler process's requests."""
    here = set()
    for row in rows:
        if mode == "interpreter":
            continue
        first = row["key"] not in seen
        replay = row["replays"]
        if not replay:
            require(row["resident"] == resident, row)
        if resident == "on" and not replay and row["key"] in here:
            # A later request for a key in the same process: the resident
            # image, with no store read or write, compilation or load.
            require(row["state"] == "resident" and not row["published"]
                    and row["hits"] == 1, row)
            require([row[k] for k in COUNTS] == [0, 0, 0, 1], row)
            seen.add(row["key"])
            continue
        if not replay:
            here.add(row["key"])
            require(row["loads"] + row.get("hits", 0) == row["executions"] == 1
                    and row.get("hits", 0) == 0, row)
        if mode == "warm":
            require(replay and not row["staged"] and row["proof"] in ("hit", "memory"),
                    f"warm miss {row}")
        if mode == "disabled":
            require(row["state"] == "disabled" and not row["published"]
                    and row["proof"] in ("bypass", "memory"), row)
        elif first:
            require(not replay and row["published"] and row["state"] == "miss", row)
        elif not replay:
            require(row["state"] == "hit" and not row["published"], row)
        build = int(first or mode == "disabled")
        require([row[k] for k in COUNTS] == [build, build, 1-replay, 1-replay], row)
        seen.add(row["key"])


def signature(rows):
    return [[r[k] for k in ("producer", "name", "depth", "budget", "sealed", "site")]
            for r in rows]


def settings(mode, namespace, resident="off"):
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_MACRO_")}
    env.update(GTI_MACRO_ENGINE="interpreter" if mode == "interpreter" else "aot",
               GTI_TRACE_MACRO_UNITS="1", GTI_TRACE_MACRO_LIBRARY_KEYS="1",
               GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_MACRO_RESIDENT=resident,
               GTI_MACRO_RESIDENT_IDLE="0",
               # A build that enforces the lifetime check reuses no proof.
               GTI_NATIVE_BORROW_CHECK="0")
    if mode in ("admission", "disabled", "interpreter"):
        env["GTI_MACRO_DISABLE_REPLAY"] = "1"
    if mode in ("disabled", "interpreter"):
        env["GTI_MACRO_DISABLE_CACHE"] = "1"
    return env


def compile_case(gti, source, folder, mode, namespace, flags=(), resident="off"):
    mir = folder / "program.mir"
    mir.unlink(missing_ok=True)
    process = subprocess.run([gti, source.name, "--emit-mir", "-o", mir,
                              "--progress=never", "--color=never", *flags],
                             cwd=source.parent, env=settings(mode, namespace, resident),
                             capture_output=True, text=True, timeout=2400)
    stderr = process.stderr
    (folder / (mode + ".log")).write_text(stderr)
    require(process.returncode in (0, 65) and "internal compiler error" not in stderr,
            f"{source} {mode} exit {process.returncode}")
    rows = trace(stderr, mode)
    diagnostics = [s for s in stderr.splitlines() if not s.startswith("macro-")]
    require((process.returncode == 0) == mir.exists(), f"{source} missing or stale MIR")
    digest = hashlib.sha256(mir.read_bytes()).hexdigest() if mir.exists() else None
    value = dict(requests=rows, status=process.returncode, mir=digest,
                 diagnostics=diagnostics, stdout=process.stdout)
    (folder / (mode + ".json")).write_text(json.dumps(value, indent=2))
    return value


def compare(value, reference, mode):
    for key in ("status", "diagnostics", "mir", "stdout"):
        require(value[key] == reference[key], f"{mode} different {key}")
    rows, inventory = value["requests"], reference["requests"]
    require(signature(rows) == signature(inventory), f"{mode} different invocation or outcome")
    if mode != "interpreter":
        require([r["key"] for r in rows] == [r["key"] for r in inventory],
                f"{mode} different library identities")


def audit(gti, sources, out, flags=(), expected=None, resident="off"):
    out.mkdir(parents=True)
    home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
    spaces = {mode: secrets.token_hex(32) for mode in MODES}
    spaces["warm"] = spaces["cold"]
    roots = {home / f".gti-macro-{kind}-v1" / space
             for space in spaces.values() for kind in ("libraries", "producers", "expansions")}
    require(all(not root.exists() for root in roots), "namespace collision")
    report = {"compiler": hashlib.sha256(gti.read_bytes()).hexdigest(),
              "sources": list(map(str, sources)), "modes": {}}
    try:
        cold = set()
        for mode in MODES:
            seen = set()
            if mode == "warm":
                seen.update(cold)
            counts = Counter()
            for i, source in enumerate(sources):
                folder = out / str(i)
                folder.mkdir(exist_ok=True)
                value = compile_case(gti, source, folder, mode, spaces[mode], flags, resident)
                rows = value["requests"]
                require(rows, f"{source}: no requests")
                if expected is not None:
                    require(len(rows) == expected, f"{source}: expected {expected} requests")
                if mode != "admission":
                    compare(value, json.loads((folder / "admission.json").read_text()), mode)
                verify(rows, mode, seen, resident)
                counts["requests"] += len(rows)
                for r in rows:
                    counts.update({k: r.get(k, 0) for k in (*COUNTS, "staged", "replays", "hits")})
            if mode == "cold":
                cold = seen
            if mode in ("interpreter", "disabled"):
                require(not any(p.exists() for p in roots if p.name == spaces[mode]),
                        f"{mode} created persistent records")
            counts["keys"] = len(seen)
            report["modes"][mode] = counts
            (out / "report.json").write_text(json.dumps(report, indent=2))
            print(mode, dict(counts), flush=True)
    finally:
        for root in roots:
            if root.exists():
                shutil.rmtree(root)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gti", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--expected", type=int, help="required requests per source")
    parser.add_argument("--resident", choices=("on", "off"), default="on")
    parser.add_argument("source", type=Path, nargs="+")
    args = parser.parse_args()
    audit(args.gti.resolve(), [p.resolve() for p in args.source], args.out.resolve(),
          expected=args.expected, resident=args.resident)
