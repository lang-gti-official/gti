"""Counted evidence from one compile's macro trace (RFC 0020 Phase 6, B1-B3).

The worker and the semantic stage print one line per event with
GTI_TRACE_MACRO_UNITS=1 (and keys with GTI_TRACE_MACRO_LIBRARY_KEYS=1):

    macro-request  request=ID producer=P name=N engine=E depth=D steps=S
    macro-proof    request=ID state=S staged=0|1 steps=S
    macro-library  request=ID key=K state=S compilations=C links=L loads=1 executions=1 published=P
                   Phase 5 adds, after published=: resident_hits=0|1 evictions=N resident_retries=0|1
                   worker=PID|-1 worker_serial=N generation=N waited=0|1 mode=on|compare
    macro-resident worker  request=ID event=start|retire reason=R ...
    macro-resident evict   request=ID key=K generation=G where=table|worker reason=bound|retired|death active=0 ...
    macro-resident retry   request=ID ...
    macro-resident compare request=ID ...    (GTI_MACRO_RESIDENT=compare: the one-shot run beside the resident one)
    macro-resident summary compilations= links= loads= resident_hits= store_hits= executions= evictions=
                           workers_started= worker_deaths= retries=   (one per compiler process, no request)
    macro-replay   request=ID engine=aot steps=S observations=O compilations=0 links=0 loads=0 executions=0
    macro-input    request=ID queries=Q observations=O ...
    macro-worker   request=ID pid=...
    macro-outcome  request=ID producer=P steps=S failure=F sealed=...
    macro-execution engine=E steps=S failure=F function=F block=B instruction=I

counts() sums them per compile; requests() keeps them per request, so a test
can say which request did what and why. Lines the parser does not know are
ignored, and a known line that does not parse is an error (never a silent
zero).

Phase 5 (resident libraries, phase5/design-L.md section 6): a compiler with
resident workers prints resident_hits= on every macro-library line, so a log
has them on all such lines or on none (a compiler from before Phase 5); a
mix is an error. Where they are present, every macro-library line must do
exactly one of load or resident hit per execution: loads + resident_hits ==
executions. A retried request (resident_retries > 0, a worker died) is
exempt from that one equation and is counted, so a counted run can require
zero retries."""
from __future__ import annotations

import re
from dataclasses import dataclass, field

FIELD = re.compile(r"(\w+)=(\S+)")
KINDS = ("macro-request", "macro-proof", "macro-library", "macro-library-key", "macro-replay",
         "macro-input", "macro-worker", "macro-outcome", "macro-execution", "macro-native",
         "macro-run", "macro-resident")


class TraceError(ValueError):
    pass


def fields(line: str) -> tuple[str, dict[str, str]]:
    kind, _, rest = line.partition(" ")
    if line.strip() == "macro-replay":
        # A dependency project's own reuse (semantic_macro.cpp), in memory,
        # with no request: never persistent storage.
        return "project-replay", {}
    got = dict(FIELD.findall(rest))
    if kind == "macro-resident":
        sub = rest.split(" ", 1)[0]
        if sub not in ("worker", "evict", "retry", "summary", "compare"):
            raise TraceError(f"unknown macro-resident line: {line!r}")
        kind = f"macro-resident-{sub}"
        if sub == "summary":
            return kind, got
    if kind != "macro-execution" and kind != "macro-run" and "request" not in got:
        raise TraceError(f"no request= in {line!r}")
    return kind, got


@dataclass
class Request:
    id: str
    producer: str | None = None
    name: str | None = None
    engine: str | None = None
    proof: str | None = None          # macro-proof state (hit, memory, staged, ...)
    staged: int = 0
    library: str | None = None        # macro-library state
    key: str | None = None
    compilations: int = 0
    links: int = 0
    loads: int = 0
    executions: int = 0
    published: int = 0
    replayed: bool = False
    images: list = field(default_factory=list)  # sha256 of each image a worker loaded
    observations: int | None = None
    outcome: dict = field(default_factory=dict)
    resident_hits: int = 0
    evictions: int = 0                # entries this request's completion evicted (macro-library evictions=)
    retries: int = 0
    worker: str | None = None         # the worker's serial (worker_serial=), unique in the process; pid may repeat
    worker_events: list = field(default_factory=list)  # (event, reason) of "macro-resident worker"
    evicted: list = field(default_factory=list)        # (generation, where, reason, worker serial) of "macro-resident evict"
    retry_lines: int = 0
    compare_lines: int = 0
    resident_key: str | None = None   # macro-library resident_key= (ff62bd193), the table's key
    evicted_keys: list = field(default_factory=list)   # (generation, resident key, library key) per evict line
    generation: str | None = None     # the resident entry this request used (macro-library generation=)

    @property
    def work(self) -> str:
        """What the request cost: replay, load (library present), compile, or none."""
        if self.replayed:
            return "replay"
        if self.compilations:
            return "compile"
        if self.loads:
            return "load"
        if self.resident_hits:
            return "resident"
        return "none"


def requests(log: str) -> dict[str, Request]:
    reqs: dict[str, Request] = {}
    marked = [" resident_hits=" in l for l in log.splitlines() if l.startswith("macro-library ")]
    if any(marked) and not all(marked):
        raise TraceError(f"resident_hits= on {sum(map(bool, marked))} of {len(marked)} macro-library lines")
    for line in log.splitlines():
        kind = line.split(" ", 1)[0]
        if kind not in KINDS or kind in ("macro-execution", "macro-run"):
            continue
        kind, f = fields(line)
        if kind in ("project-replay", "macro-resident-summary"):
            continue
        r = reqs.setdefault(f["request"], Request(f["request"]))
        try:
            if kind == "macro-request":
                r.producer, r.name, r.engine = f.get("producer"), f.get("name"), f.get("engine")
            elif kind == "macro-proof":
                r.proof, r.staged = f["state"], r.staged + int(f["staged"])
            elif kind == "macro-library":
                r.library, r.key = f["state"], f["key"]
                r.compilations += int(f["compilations"])
                r.links += int(f["links"])
                r.loads += int(f["loads"])
                r.executions += int(f["executions"])
                r.published += int(f.get("published", 0))
                if "resident_hits" in f:
                    hits, retries = int(f["resident_hits"]), int(f.get("resident_retries", 0))
                    loads, runs = int(f["loads"]), int(f["executions"])
                    if hits not in (0, 1) or (not retries and loads + hits != runs):
                        raise TraceError(f"loads + resident_hits != executions: {line!r}")
                    r.resident_hits += hits
                    r.evictions += int(f["evictions"])
                    r.retries += retries
                    r.worker = f["worker_serial"] if f["worker"] != "-1" else None
                    r.generation = f["generation"]
                    r.resident_key = f.get("resident_key")
            elif kind == "macro-library-key":
                r.key = r.key or f["key"]
            elif kind == "macro-replay":
                for k in ("compilations", "links", "loads", "executions"):
                    if f.get(k) != "0":
                        raise TraceError(f"a replay that did work: {line!r}")
                r.replayed = True
                r.observations = int(f["observations"])
            elif kind == "macro-worker":
                if "image" in f:
                    r.images.append(f["image"])
            elif kind == "macro-resident-worker":
                r.worker_events.append((f["event"], f.get("reason")))
            elif kind == "macro-resident-evict":
                if f["active"] != "0":
                    raise TraceError(f"an active entry was evicted: {line!r}")
                r.evicted.append((f["generation"], f["where"], f.get("reason"), f["serial"]))
                r.evicted_keys.append((f["generation"], f["key"], f.get("library")))
            elif kind == "macro-resident-retry":
                r.retry_lines += 1
            elif kind == "macro-resident-compare":
                r.compare_lines += 1
            elif kind == "macro-input":
                r.observations = int(f["observations"])
            elif kind == "macro-outcome":
                r.outcome = f
        except KeyError as e:
            raise TraceError(f"{kind} without {e}: {line!r}") from None
    return reqs


def counts(log: str) -> dict[str, int]:
    reqs = requests(log).values()
    return {
        "requests": sum(1 for r in reqs if r.name is not None),
        "staged": sum(r.staged for r in reqs),
        "compiled": sum(r.compilations for r in reqs),
        "linked": sum(r.links for r in reqs),
        "loaded": sum(r.loads for r in reqs),
        "executed": sum(r.executions for r in reqs),
        "replayed": sum(1 for r in reqs if r.replayed),
        "published": sum(r.published for r in reqs),
        # Phase 5; all zero for a compiler from before it (resident() says which).
        "resident": sum(r.resident_hits for r in reqs),
        "evicted": sum(r.evictions for r in reqs),
        "evict_lines": sum(len(r.evicted) for r in reqs),
        "retries": sum(r.retries for r in reqs),
        "workers_started": sum(1 for r in reqs for e in r.worker_events if e[0] == "start"),
        "interpreted": log.count("\nmacro-run ") + log.startswith("macro-run "),
    }


def resident(log: str) -> bool:
    """Did this compiler print Phase 5 resident counts?"""
    return bool(re.search(r"^macro-library .*\bresident_hits=", log, re.M))


def summary(log: str) -> dict[str, int]:
    """The process's "macro-resident summary" totals. The compiler prints the
    line after each eviction and at exit, each with its running totals, so
    the last line holds them all. One compiler process per log."""
    lines = [l for l in log.splitlines() if l.startswith("macro-resident summary")]
    return {k: int(v) for k, v in fields(lines[-1])[1].items()} if lines else {}


def summary_agrees(log: str) -> list[str]:
    """Every summary total equals the sum of the per-request lines."""
    s = summary(log)
    if not resident(log):
        return []
    if not s:
        return ["no macro-resident summary line"]
    reqs = requests(log).values()
    mine = {"compilations": sum(r.compilations for r in reqs), "links": sum(r.links for r in reqs),
            "loads": sum(r.loads for r in reqs), "resident_hits": sum(r.resident_hits for r in reqs),
            "executions": sum(r.executions for r in reqs), "evictions": sum(r.evictions for r in reqs),
            "retries": sum(r.retries for r in reqs),
            "workers_started": sum(1 for r in reqs for e in r.worker_events if e[0] == "start")}
    return [f"summary {k}={s.get(k)} but the requests give {v}" for k, v in mine.items() if s.get(k) != v]


def resident_order(log: str) -> list[str]:
    """Phase 5 (one compilation and one load per identity while resident):
    in trace order, per worker (by its serial), a resident hit only on a key
    that worker loaded before, and no second load of a key it still holds.
    An evict line with where=worker frees the entry of its generation= in
    the worker of its serial= (its pid= can be -1 after a death):
    its key= is the resident table's own key, not the library key that
    macro-library prints (a2fabf69a), so the generation links the two.
    Empty for a compiler from before Phase 5."""
    if not resident(log):
        return []
    held: dict[str, set[str]] = {}
    key_of: dict[str, str] = {}  # generation -> library key
    resident_of: dict[str, str] = {}  # generation -> resident key, where printed (ff62bd193)
    why = []
    for r in requests(log).values():
        if r.generation is not None and r.key is not None:
            key_of.setdefault(r.generation, r.key)
        if r.generation is not None and r.resident_key:
            if resident_of.setdefault(r.generation, r.resident_key) != r.resident_key:
                why.append(f"request {r.id}: generation {r.generation} with two resident keys")
        for generation, key, library in r.evicted_keys:  # the evict line names the same entry
            if generation in resident_of and key != resident_of[generation]:
                why.append(f"request {r.id}: evicted generation {generation} as {key}, used as {resident_of[generation]}")
            if library not in (None, "unavailable") and generation in key_of and library != key_of[generation]:
                why.append(f"request {r.id}: evicted generation {generation} as library {library}, used as {key_of[generation]}")
        if r.key is not None and r.worker is not None and not r.replayed:
            mine = held.setdefault(r.worker, set())
            if r.resident_hits and r.key not in mine:
                why.append(f"request {r.id}: a resident hit on {r.key}, which worker {r.worker} never loaded")
            if r.loads and not r.retries and r.key in mine:
                why.append(f"request {r.id}: worker {r.worker} loaded {r.key} again while it held it")
            mine.add(r.key)
        for generation, where, _, serial in r.evicted:  # after this request; only that worker's copy
            if where == "worker":
                if generation not in key_of:
                    why.append(f"request {r.id}: evicted generation {generation}, which no request used")
                held.setdefault(serial, set()).discard(key_of.get(generation))
    return why


def storage_events(log: str) -> int:
    """Trace lines only the persistent macro storage path prints. Zero for
    an engine that never reaches it (interpreter, in-process JIT)."""
    return len(re.findall(r"^macro-(?:proof|library|library-key|replay) request=", log, re.M))


def in_process(log: str) -> dict[str, int]:
    """In-process JIT evidence (GTI_NATIVE_MACRO_TRACE=1): macros that ran
    as machine code, macros that ran interpreted."""
    rows = re.findall(r"^(native|interpreted) macro:.*?\bentries=(\d+)", log, re.M)
    return {"jit": sum(1 for k, n in rows if k == "native" and int(n) > 0),
            "interpreted": sum(1 for k, n in rows if k == "interpreted" or int(n) == 0)}


def refusal(log: str) -> str | None:
    """Why this run did not have working persistent storage, or None."""
    for r in requests(log).values():
        if r.library in ("unavailable", "disabled") or r.key == "unavailable":
            return f"request {r.name}: library state={r.library} key={r.key}"
    return None


def image_of(log: str) -> dict[str, str]:
    """Library key -> digest of the image loaded for it."""
    return {r.key: r.images[-1] for r in requests(log).values() if r.key and r.images}


def executions(log: str) -> list[str]:
    """The ordered execution tuples (engine, steps, failure, site)."""
    return re.findall(r"^macro-execution (.*)$", log, re.M)


def diagnostics(log: str) -> list[str]:
    return [l for l in log.splitlines() if ": error[" in l or ": note:" in l or ": warning[" in l]


def keys(log: str) -> list[str]:
    return [r.key for r in requests(log).values() if r.key]
