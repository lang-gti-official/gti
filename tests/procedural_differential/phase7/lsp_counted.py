#!/usr/bin/env python3
"""RFC 0020 Phase 7, D5: counted checks of gti_lsp with native macros (B).

    lsp_counted.py PREFIX OUT [--rounds N] [--engine aot|unset] [--source TREE] [--size K]

PREFIX holds bin/gti_lsp (an installed prefix) or gti_lsp at its root (a build
tree). The server runs with GTI_MACRO_ENGINE unset by default (the native
default after N's commit 3); --engine aot sets it for builds before the flip.
Every server gets a fresh private 64-hex namespace; "default" is listed
before and after and must not change. Unit trace on (GTI_TRACE_MACRO_UNITS=1),
so the log shows which engine ran (D1b); replay off.

A sampler records every descendant process of the server (pid, parent,
command) every 20 ms. A "worker" is a descendant whose command is the gti
compiler (the procedural worker argv modes), or any descendant at all for the
"left behind" counts, which use every recorded descendant.

Counted cases, each repeated --rounds times, each count expected zero:
  exit      open a document with macros, publish, shutdown + exit:
            descendants alive 2 s after the server is gone
  kill      SIGKILL the server while its worker is compiling or executing:
            descendants alive 2 s later
  cancel    a newer version (didChange) and a didClose arrive while the
            native library for the first is compiling: descendants that
            outlive the server's exit, zombies of the server while it runs,
            and orphans (descendants re-parented away from the server)
  stale     injected delays: version v needs a fresh native library (the
            library overlay gets a new constant, a compile of about --size
            functions, measured per run), version v+1 is sent 0.2 s later;
            any publishDiagnostics for a version older than the newest one
            sent, received after that newer one was sent, counts. Also a
            version published after a later version was published counts.
Checked cases (each round must hold):
  refusal   a macro native refuses and the interpreter runs (procedural_refusal_reported's REFUSED):
            published as an error diagnostic of the refusal class naming the
            macro, the server answers a request afterwards and is alive
  death     SIGKILL every worker started for a request (one death is retried
            on a fresh worker by design): an error diagnostic of the
            could-not-run class naming the macro; the server answers a request
            and the next version publishes, clean, with a fresh worker
Validity: every case requires the trace to show the native engine ran
(engine=aot and a macro-worker line), so a server that never starts native
cannot pass by doing nothing.

The diagnostic classes are matched by REFUSAL and COULD_NOT_RUN below. With
--source TREE the tool checks that both texts occur in that tree's
src/driver and src/compiler, so the patterns follow N's commit, not a message.
Writes OUT/report.json and prints one line per case; exit 1 on any count or
check that fails."""
from __future__ import annotations

import argparse
import json
import os
import re
import select
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent / "phase6"  # this tools tree's own project.py
sys.path.insert(0, str(TOOLS))
import project as P  # noqa: E402

# N's commit 2 texts, as relayed; --source checks them against the commit.
REFUSAL = re.compile(r"The native macro engine does not support procedural macro '([^']+)'")
COULD_NOT_RUN = re.compile(r"The native macro engine could not run procedural macro '([^']+)'")
# The two class prefixes and the subject, as separate literals (N's semantic_diagnostics.cpp builds
# "<prefix>" + "procedural macro 'M'" + ": " + detail).
SOURCE_TEXTS = ('"The native macro engine does not support "', '"The native macro engine could not run "',
                '"procedural macro \'"')

# A macro native code refuses and the interpreter runs: procedural_refusal_reported's REFUSED (a comma whose value is
# text, on a branch that never runs). Today's CLI text: "... Forced AOT macro execution failed: procedural host:
# unsupported text producer"; after N's commit 2 the refusal class.
REFUSED_LIBRARY = ("export module library;\nimport std.syntax;\nimport std.string_view;\nimport std.optional;\n"
          "import std.string_view;\n"
          "constexpr int helper() { mut int k = 0; if (k == 5) { "
          "std::string_view b = (k = 1, \"abc\"); return int(b.size()); } return 3; }\n"
          "export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {\n"
          "  if (helper() == 3) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));\n"
          "  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), \"wrong\");\n}\n")
CHOOSE = 'import "library.gti";\nint main() { return choose!({42}); }\n'


def big_library(size: int, salt: int) -> str:
    """A macro library whose native compile takes seconds: size small functions."""
    funcs = "\n".join(f"constexpr int f{i}(int x) {{ mut int s = x + {salt}; for (mut int k = 0; k < {i % 7 + 2}; k += 1) "
                      f"{{ s = s * 3 + {i}; s = s % 1000003; }} return s; }}" for i in range(size))
    # One statement per call: a single expression of hundreds of terms overflows the compiler's stack
    # (rc 139 with no diagnostic at 600 terms, on 8454f0e81 and on N's build alike; a separate finding).
    calls = " ".join(f"s = (s + f{i}(1)) % 1000003;" for i in range(size))
    return (f"export module library;\nimport std.syntax;\n{funcs}\nconstexpr int total() {{ mut int s = 0; {calls} return s % 7; }}\n"
            "export #macro(proc) std::syntax::expr pick(std::syntax::tokens input) {\n"
            "  if (total() >= 0) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));\n"
            "  return std::syntax::parse(std::syntax::slice(input, 2u64, 3u64));\n}\n")


def pick_main(tag: int) -> str:
    """Each version differs in its text (a comment) and is otherwise valid."""
    return f'import "library.gti";\n// version tag {tag}\nint main() {{ return pick!{{ 0 1 }}; }}\n'


def frame(message: dict) -> bytes:
    body = json.dumps(message).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body


def processes() -> dict[int, tuple[int, str]]:
    out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,comm="], capture_output=True, text=True).stdout
    table = {}
    for line in out.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[0].isdigit():
            table[int(parts[0])] = (int(parts[1]), parts[2])
    return table


def alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


class Server:
    def __init__(self, lsp: Path, root: Path, engine: str | None, label: str):
        self.root, self.label = root, label
        self.ns = P.new_namespace(f"phase7-lsp {label}")
        env = {k: v for k, v in os.environ.items() if not k.startswith(("GTI_MACRO_", "GTI_NATIVE_MACRO", "GTI_TRACE_MACRO"))}
        env.update(GTI_MACRO_CACHE_NAMESPACE=self.ns, GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1")
        if engine:
            env["GTI_MACRO_ENGINE"] = engine
        self.log = root / f"{label}.server.log"
        self.err = self.log.open("w")
        self.process = subprocess.Popen([str(lsp)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err,
                                        env=env, cwd=root)
        self.buffer, self.messages, self.sent = b"", [], []  # sent: (time, uri, version)
        self.versions: dict[Path, int] = {}
        self.seen: dict[int, tuple[int, str]] = {}  # every descendant ever observed
        self.reparented: set[int] = set()
        self.zombies: set[int] = set()
        self._stop = threading.Event()
        self._sampler = threading.Thread(target=self._sample, daemon=True)
        self._sampler.start()
        self.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                   "params": {"rootUri": root.as_uri(), "capabilities": {}}})
        self.wait(lambda m: m.get("id") == 1)
        self.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        self.next_id = 100

    def _sample(self):
        while not self._stop.is_set():
            table = processes()
            mine = {self.process.pid}
            changed = True
            while changed:
                changed = False
                for pid, (ppid, _) in table.items():
                    if ppid in mine and pid not in mine:
                        mine.add(pid)
                        changed = True
            for pid in mine - {self.process.pid}:
                ppid, comm = table[pid]
                if pid in self.seen and ppid != self.seen[pid][0] and self.seen[pid][0] in mine:
                    pass
                self.seen.setdefault(pid, (ppid, comm))
            # a descendant seen before whose parent is now outside the tree was re-parented (orphaned)
            for pid, (ppid0, _) in list(self.seen.items()):
                if pid in table and pid not in mine and self.process.poll() is None:
                    self.reparented.add(pid)
            out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,stat="], capture_output=True, text=True).stdout
            for line in out.splitlines():
                p = line.split()
                if len(p) == 3 and p[1] == str(self.process.pid) and p[2].startswith("Z"):
                    self.zombies.add(int(p[0]))
            time.sleep(0.02)

    def workers(self) -> list[int]:
        return [pid for pid, (_, comm) in self.seen.items() if "gti" in Path(comm).name]

    def send(self, message: dict):
        self.process.stdin.write(frame(message))
        self.process.stdin.flush()

    def pump(self, timeout: float):
        ready, _, _ = select.select([self.process.stdout], [], [], timeout)
        if not ready:
            return
        chunk = os.read(self.process.stdout.fileno(), 1 << 16)
        if not chunk:
            raise EOFError("gti_lsp closed its output")
        self.buffer += chunk
        while (end := self.buffer.find(b"\r\n\r\n")) >= 0:
            length = int(re.search(rb"Content-Length: (\d+)", self.buffer[:end]).group(1))
            if len(self.buffer) < end + 4 + length:
                return
            m = json.loads(self.buffer[end + 4:end + 4 + length])
            m["_received"] = time.monotonic()
            self.messages.append(m)
            self.buffer = self.buffer[end + 4 + length:]

    def wait(self, predicate, timeout: float = 120):
        deadline, seen = time.monotonic() + timeout, 0
        while time.monotonic() < deadline:
            for m in self.messages[seen:]:
                if predicate(m):
                    return m
            seen = len(self.messages)
            self.pump(0.05)
        raise TimeoutError(f"{self.label}: timed out waiting; last messages {self.messages[-3:]}")

    def settle(self, seconds: float):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            try:
                self.pump(0.05)
            except EOFError:
                return

    def open(self, path: Path, text: str) -> int:
        self.versions[path] = 1
        self.sent.append((time.monotonic(), path.as_uri(), 1))
        self.send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
                   "params": {"textDocument": {"uri": path.as_uri(), "languageId": "gti", "version": 1, "text": text}}})
        return 1

    def change(self, path: Path, text: str) -> int:
        self.versions[path] += 1
        v = self.versions[path]
        self.sent.append((time.monotonic(), path.as_uri(), v))
        self.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                   "params": {"textDocument": {"uri": path.as_uri(), "version": v}, "contentChanges": [{"text": text}]}})
        return v

    def close_doc(self, path: Path):
        self.send({"jsonrpc": "2.0", "method": "textDocument/didClose", "params": {"textDocument": {"uri": path.as_uri()}}})

    def published(self, path: Path, version: int | None = None) -> list[dict]:
        return [m for m in self.messages if m.get("method") == "textDocument/publishDiagnostics"
                and m["params"]["uri"] == path.as_uri() and (version is None or m["params"].get("version") == version)]

    def errors(self, path: Path, version: int, timeout: float = 120) -> list[str]:
        m = self.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                      and m["params"]["uri"] == path.as_uri() and m["params"].get("version") == version, timeout)
        return [d["message"] for d in m["params"]["diagnostics"] if d.get("severity") == 1]

    def answers(self, path: Path) -> bool:
        """The server answers a request (documentSymbol) and is still running."""
        self.next_id += 1
        rid = self.next_id
        try:
            self.send({"jsonrpc": "2.0", "id": rid, "method": "textDocument/documentSymbol",
                       "params": {"textDocument": {"uri": path.as_uri()}}})
            self.wait(lambda m: m.get("id") == rid, 60)
        except (TimeoutError, EOFError, BrokenPipeError):
            return False
        return self.process.poll() is None

    def trace(self) -> str:
        if not self.err.closed:
            self.err.flush()
        return self.log.read_text(errors="replace")

    def native_ran(self) -> bool:
        t = self.trace()
        return bool(re.search(r"^macro-request .*engine=aot", t, re.M)) and bool(re.search(r"^macro-worker ", t, re.M))

    def shutdown(self):
        try:
            self.send({"jsonrpc": "2.0", "id": 99, "method": "shutdown", "params": None})
            self.wait(lambda m: m.get("id") == 99, 60)
            self.send({"jsonrpc": "2.0", "method": "exit", "params": None})
            self.process.wait(timeout=20)
        finally:
            self.finish()

    def kill(self):
        self.process.send_signal(signal.SIGKILL)
        self.process.wait()
        self.finish()

    def finish(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        time.sleep(0.1)
        self._stop.set()
        self._sampler.join()
        self.err.close()

    def left(self, grace: float = 2.0) -> list[int]:
        """Descendants still alive grace seconds after the server is gone. Stopped by id."""
        time.sleep(grace)
        return [pid for pid in self.seen if alive(pid) and processes().get(pid, (0, ""))[1] == self.seen[pid][1]]

    def retire(self):
        P.retire(self.ns)


def workspace(out: Path, label: str, library: str, main: str) -> tuple[Path, Path, Path]:
    root = out / label
    if root.exists():
        P.set_aside(root)
    root.mkdir(parents=True)
    (root / "library.gti").write_text(library)
    (root / "main.gti").write_text(main)
    return root, root / "library.gti", root / "main.gti"


def stale_count(s: Server, path: Path) -> list[str]:
    """Publishes of an older version received after a newer version was sent, or after a newer one was published."""
    bad = []
    uri = path.as_uri()
    sends = [(t, v) for t, u, v in s.sent if u == uri]
    newest_published = 0
    for m in s.published(path):
        v, t = m["params"].get("version"), m["_received"]
        if v is None:
            bad.append("a publish without a version")
            continue
        newer = [tt for tt, vv in sends if vv > v and tt < t]
        if newer:
            bad.append(f"version {v} published {t - min(newer):.2f}s after version {v + 1} or later was sent")
        if v < newest_published:
            bad.append(f"version {v} published after version {newest_published}")
        newest_published = max(newest_published, v)
    return bad


def case_exit(lsp, out, engine, r, size):
    root, lib, main = workspace(out, f"exit-{r}", big_library(size // 4, r), pick_main(0))
    s = Server(lsp, root, engine, f"exit-{r}")
    s.open(main, pick_main(0))
    errs = s.errors(main, 1)
    ran = s.native_ran()
    s.shutdown()
    left = s.left()
    s.retire()
    return {"count": len(left), "left": left, "native": ran, "errors": errs, "workers": s.workers()}


def case_kill(lsp, out, engine, r, size):
    root, lib, main = workspace(out, f"kill-{r}", big_library(size, r), pick_main(0))
    s = Server(lsp, root, engine, f"kill-{r}")
    s.open(main, pick_main(0))
    deadline = time.monotonic() + 60
    while not s.workers() and time.monotonic() < deadline:  # kill while the worker exists, before it publishes
        s.pump(0.02)
    ran = bool(s.workers())
    s.kill()
    left = s.left()
    s.retire()
    return {"count": len(left), "left": left, "native": ran and "engine=aot" in s.trace(), "workers": s.workers()}


def case_cancel(lsp, out, engine, r, size):
    root, lib, main = workspace(out, f"cancel-{r}", big_library(size, r), pick_main(0))
    s = Server(lsp, root, engine, f"cancel-{r}")
    s.open(main, pick_main(0))
    deadline = time.monotonic() + 60
    while not s.workers() and time.monotonic() < deadline:
        s.pump(0.02)
    first = s.change(main, pick_main(1))       # supersede while version 1 compiles
    s.close_doc(main)                           # and close it
    s.settle(3.0)
    s.open(main, pick_main(2))
    errs = s.errors(main, 1, 180)               # a reopened document starts again at version 1
    ran = s.native_ran()
    zombies, orphans = sorted(s.zombies), sorted(s.reparented)
    s.shutdown()
    left = s.left()
    s.retire()
    return {"count": len(left) + len(zombies) + len(orphans), "left": left, "zombies": zombies, "orphans": orphans,
            "native": ran, "superseded": first, "errors": errs}


def case_stale(lsp, out, engine, r, size):
    root, lib, main = workspace(out, f"stale-{r}", big_library(size, 1000 + r), pick_main(0))
    s = Server(lsp, root, engine, f"stale-{r}")
    s.open(lib, big_library(size, 1000 + r))
    s.open(main, pick_main(0))
    s.errors(main, 1, 180)
    started = time.monotonic()
    s.change(lib, big_library(size, 2000 + r))   # version 2 of main needs a new native library: the delay
    slow = s.change(main, pick_main(1))
    time.sleep(0.2)
    s.change(lib, big_library(size, 3000 + r))
    newest = s.change(main, pick_main(2))
    s.errors(main, newest, 300)
    s.settle(2.0)
    bad = stale_count(s, main)
    ran = s.native_ran()
    compiles = len(re.findall(r"^macro-library .*compilations=1", s.trace(), re.M))
    s.shutdown()
    s.left(0.5)
    s.retire()
    return {"count": len(bad), "stale": bad, "native": ran, "slow_version": slow, "newest": newest,
            "native_compiles": compiles, "seconds": round(time.monotonic() - started, 2)}


def case_refusal(lsp, out, engine, r, size):
    root, lib, main = workspace(out, f"refusal-{r}", REFUSED_LIBRARY, CHOOSE)
    s = Server(lsp, root, engine, f"refusal-{r}")
    s.open(main, CHOOSE)
    errs = s.errors(main, 1)
    refused = [e for e in errs if (m := REFUSAL.search(e)) and m[1] == "choose"]
    ok = s.answers(main)
    t = s.trace()
    s.shutdown()
    left = s.left(0.5)
    s.retire()
    return {"ok": bool(refused) and ok and not left, "errors": errs, "answers": ok, "left": left,
            "native": "engine=aot" in t}


def case_death(lsp, out, engine, r, size):
    """A single worker death is retried on a fresh worker (the trace says "retried on a fresh worker"),
    so every worker this server starts for version 1 is killed, by id, until version 1 publishes:
    the retry's death must then reach the editor as a could-not-run diagnostic naming the macro."""
    root, lib, main = workspace(out, f"death-{r}", big_library(size, 5000 + r), pick_main(0))
    s = Server(lsp, root, engine, f"death-{r}")
    s.open(main, pick_main(0))
    killed: list[int] = []
    deadline = time.monotonic() + 300
    while not s.published(main, 1) and time.monotonic() < deadline and len(killed) < 6:
        for p in s.workers():
            if p not in killed and alive(p):
                os.kill(p, signal.SIGKILL)  # our own server's worker
                killed.append(p)
        s.pump(0.02)
    errs = s.errors(main, 1, 60) if killed else []
    died = [e for e in errs if (m := COULD_NOT_RUN.search(e)) and m[1] == "pick"]
    t = s.trace()
    retried = len(re.findall(r"retried on a fresh worker", t))
    ok = s.answers(main)
    before = set(s.workers())
    nxt = s.change(main, pick_main(9))
    errs2 = s.errors(main, nxt, 300)
    fresh = bool(set(s.workers()) - before)
    s.shutdown()
    left = s.left(0.5)
    s.retire()
    return {"ok": bool(killed) and bool(died) and ok and not errs2 and fresh and not left, "killed": killed,
            "retried": retried, "errors": errs, "answers": ok, "next_errors": errs2, "fresh_worker": fresh,
            "left": left, "native": bool(killed)}


CASES = {"exit": case_exit, "kill": case_kill, "cancel": case_cancel, "stale": case_stale,
         "refusal": case_refusal, "death": case_death}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("prefix", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--engine", choices=("aot", "unset"), default="unset")
    ap.add_argument("--source", type=Path)
    ap.add_argument("--size", type=int, default=1200, help="functions in the delay library")
    ap.add_argument("--cases", default=",".join(CASES))
    a = ap.parse_args()
    lsp = a.prefix / "bin/gti_lsp" if (a.prefix / "bin").is_dir() else a.prefix / "gti_lsp"
    a.out.mkdir(parents=True, exist_ok=True)
    why = []
    if a.source:
        text = "".join(p.read_text(errors="replace") for d in ("src/driver", "src/compiler")
                       for p in (a.source / d).rglob("*") if p.suffix in (".cpp", ".h"))
        why += [f"the source has no {t!r}: update REFUSAL / COULD_NOT_RUN" for t in SOURCE_TEXTS if t not in text]
    watch = P.Watch()
    engine = None if a.engine == "unset" else "aot"
    report = {"gti_lsp": str(lsp), "gti_lsp_sha256": P.sha(lsp), "engine": a.engine, "rounds": a.rounds, "cases": {}}
    for name in a.cases.split(","):
        rows = []
        for r in range(1, a.rounds + 1):
            try:
                row = CASES[name](lsp, a.out, engine, r, a.size)
            except Exception as e:  # a tool or server failure is never a pass
                row = {"error": f"{type(e).__name__}: {e}"[:600], "count": None, "ok": False, "native": False}
            rows.append(row)
            if not row.get("native"):
                why.append(f"{name} round {r}: the native engine did not run (no engine=aot request or worker)")
            if "count" in row and row["count"] != 0:
                why.append(f"{name} round {r}: count {row['count']}: { {k: v for k, v in row.items() if k != 'errors'} }"[:500])
            if "ok" in row and not row["ok"]:
                why.append(f"{name} round {r}: check failed: {row}"[:500])
        report["cases"][name] = rows
        total = sum(x.get("count") or 0 for x in rows)
        print(f"{name}: {a.rounds} rounds, " + (f"count {total}" if "count" in rows[0] else
              f"{sum(bool(x.get('ok')) for x in rows)} of {a.rounds} hold"), flush=True)
    w = watch.finish()
    if w["default_changed"]:
        why.append("the default namespace changed")
    report.update(findings=why, default_changed=w["default_changed"])
    (a.out / "report.json").write_text(json.dumps(report, indent=1, default=str))
    for x in why:
        print(f"FINDING: {x}")
    print(f"lsp counted: {'BLOCKS' if why else 'every count zero, every check held'}")
    return 1 if why else 0


if __name__ == "__main__":
    sys.exit(main())
