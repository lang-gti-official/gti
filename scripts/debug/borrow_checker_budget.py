#!/usr/bin/env python3

"""Measure the compile-time budget of RFC 0021 and compare two compilers.

    python3 scripts/debug/borrow_checker_budget.py --baseline old/gti --candidate new/gti
    python3 scripts/debug/borrow_checker_budget.py --baseline old/gti --candidate old/gti
    python3 scripts/debug/borrow_checker_budget.py --baseline gti --config projects.json

The second form measures a compiler against itself, which shows the noise of the
machine. With only `--baseline` it records numbers and gives no verdict.
`--candidate-arg` and `--candidate-env` select a checker behind a developer flag.
A shadow run pays for both checkers, so its cost is the old checker plus the new one.

    row                  work over    stop over
    full build           25%          50%
    one-line edit        25%          50%
    editor diagnostics   25% + 50 ms  50% + 100 ms
    peak memory          25%          50%
    doubled function     3x           4x, or no worse than the baseline if it is over

Each row is `ok`, `rework` or `stop`, taken from medians. `?` after it means that the
spread of the samples, or the instruction count, reaches the other side of a limit:
run again with more samples. The exit status is 0 for ok, 1 for an error, 2 for
rework, 3 for stop and 4 for an uncertain ok.

The two compilers alternate, so other work on the machine affects both. On macOS the
CPU time, instructions and memory are those of `gti` alone, without the native
compilers it starts. Elsewhere they include them, and instructions are missing.
CPU time decides; wall time and instructions are shown beside it. Instructions
barely move under load, unlike time. The editor row is decided by wall time, which
is what a person waits for.

`--config` names projects outside this repository:

    {"projects": [{
      "name": "p1", "path": "/copy/of/project", "target": "app",
      "args": ["--locked"], "runs": 3, "keep": ["build/gti/packages"],
      "edit": {"file": "src/main.gti", "old": "return 0;", "new": "return {n} * 0;"}
    }]}

A project is copied for each compiler and never built in place. `keep` lists build
products that survive between full builds; use it for native dependencies only,
because anything else kept makes the build partial. `edit` replaces `old`, which must
occur exactly once, and `{n}` differs in every run so that no cache can answer.
The editor row edits the same file through `gti_lsp`, found beside each compiler.
Without `--config` a generated project is measured.
"""

from __future__ import annotations

import argparse
import ctypes
from dataclasses import asdict, dataclass, field
import json
import os
from pathlib import Path
import platform
import random
import select
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time

REWORK, STOP = 1.25, 1.50
EDITOR_REWORK_MS, EDITOR_STOP_MS = 50.0, 100.0
GROWTH_REWORK, GROWTH_STOP = 3.0, 4.0
GROWTH_TOLERANCE = 1.05
VERDICTS = ("ok", "rework", "stop")
EXIT = {"ok": 0, "rework": 2, "stop": 3}
UNCERTAIN_EXIT = 4


class MeasurementError(RuntimeError):
    pass


# ---------------------------------------------------------------------------
# Resources used by one process, without its children.
# ---------------------------------------------------------------------------


@dataclass
class Sample:
    wall_ms: float
    cpu_ms: float
    peak_mb: float | None = None
    minstructions: float | None = None


class RusageV4(ctypes.Structure):
    _fields_ = [("uuid", ctypes.c_uint8 * 16)] + [(name, ctypes.c_uint64) for name in (
        "user_time system_time pkg_idle_wkups interrupt_wkups pageins wired_size "
        "resident_size phys_footprint proc_start_abstime proc_exit_abstime "
        "child_user_time child_system_time child_pkg_idle_wkups child_interrupt_wkups "
        "child_pageins child_elapsed_abstime diskio_bytesread diskio_byteswritten "
        "cpu_time_qos_default cpu_time_qos_maintenance cpu_time_qos_background "
        "cpu_time_qos_utility cpu_time_qos_legacy cpu_time_qos_user_initiated "
        "cpu_time_qos_user_interactive billed_system_time serviced_system_time "
        "logical_writes lifetime_max_phys_footprint instructions cycles billed_energy "
        "serviced_energy interval_max_phys_footprint runnable_time").split()]


class Timebase(ctypes.Structure):
    _fields_ = [("numerator", ctypes.c_uint32), ("denominator", ctypes.c_uint32)]


def own_usage(pid: int) -> tuple[float, float, float] | None:
    """CPU milliseconds, peak MB and millions of instructions of one process.

    It also answers for a process that has exited and has not been reaped.
    """
    if sys.platform != "darwin":
        return None
    usage, base = RusageV4(), Timebase()
    library = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)
    if library.proc_pid_rusage(pid, 4, ctypes.byref(usage)):
        return None
    ctypes.CDLL(None).mach_timebase_info(ctypes.byref(base))
    ticks = usage.user_time + usage.system_time
    return (ticks * base.numerator / base.denominator / 1e6,
            usage.lifetime_max_phys_footprint / 1e6, usage.instructions / 1e6)


def run_process(command: list[str], directory: Path, log: Path, timeout: float,
                environment: dict[str, str]) -> Sample:
    start = time.perf_counter()
    with log.open("wb") as output:
        process = subprocess.Popen(command, cwd=directory, stdout=output, stderr=output,
                                   stdin=subprocess.DEVNULL, start_new_session=True,
                                   env={**os.environ, **environment})
    deadline = start + timeout
    status = None
    usage = None
    delay = 0.001
    try:
        while status is None:
            # WNOWAIT leaves the process unreaped, so its own usage can be read.
            done = os.waitid(os.P_PID, process.pid,
                             os.WEXITED | os.WNOWAIT | os.WNOHANG)
            if done is None:
                if time.perf_counter() > deadline:
                    raise MeasurementError(f"no result after {timeout:.0f} s: "
                                           f"{' '.join(command)}")
                time.sleep(delay)
                delay = min(delay * 1.5, 0.02)
                continue
            wall = (time.perf_counter() - start) * 1000
            own = own_usage(process.pid)
            _, status, usage = os.wait4(process.pid, 0)
            process.returncode = os.waitstatus_to_exitcode(status)
    finally:
        if status is None:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
    if process.returncode:
        raise MeasurementError(f"exit {process.returncode}: {' '.join(command)}\n"
                               + log.read_text(errors="replace")[-2000:])
    if own:
        return Sample(wall, *own)
    scale = 1e6 if sys.platform == "darwin" else 1e3
    return Sample(wall, (usage.ru_utime + usage.ru_stime) * 1000, usage.ru_maxrss / scale)


# ---------------------------------------------------------------------------
# Compilers, projects and the editor server.
# ---------------------------------------------------------------------------


@dataclass
class Compiler:
    label: str
    path: Path
    arguments: list[str] = field(default_factory=list)
    environment: dict[str, str] = field(default_factory=dict)

    @property
    def server(self) -> Path:
        return self.path.with_name("gti_lsp")


class Project:
    def __init__(self, entry: dict, root: Path, compiler: Compiler, timeout: float) -> None:
        self.entry, self.compiler, self.timeout = entry, compiler, timeout
        self.directory = root / f"{entry['name']}-{compiler.label}"
        self.log = root / f"{entry['name']}-{compiler.label}.log"
        shutil.copytree(entry["path"], self.directory, symlinks=True,
                        ignore=lambda folder, names:
                        {".git"} & set(names) | ({"gti"} & set(names)
                                                 if Path(folder).name == "build" else set()))
        edit = entry.get("edit")
        if edit:
            self.edited = self.directory / edit["file"]
            self.original = self.edited.read_text(encoding="utf-8")
            if self.original.count(edit["old"]) != 1:
                raise MeasurementError(f"{entry['name']}: the text to edit must occur once")
            if "{n}" not in edit["new"]:
                raise MeasurementError(f"{entry['name']}: the edit needs {{n}}")

    def text(self, number: int) -> str:
        edit = self.entry["edit"]
        return self.original.replace(edit["old"], edit["new"].replace("{n}", str(number)))

    def build(self) -> Sample:
        command = [str(self.compiler.path), "build", self.entry["target"], "--progress",
                   "never", *self.entry.get("args", []), *self.compiler.arguments]
        return run_process(command, self.directory, self.log, self.timeout,
                           self.compiler.environment)

    def clean(self) -> None:
        """Remove every build product except the kept ones."""
        build = self.directory / "build" / "gti"
        kept = [self.directory / name for name in self.entry.get("keep", [])]
        for path in sorted(build.rglob("*"), key=lambda p: len(p.parts), reverse=True):
            if any(path == k or k in path.parents or path in k.parents for k in kept):
                continue
            if path.is_dir() and not path.is_symlink():
                path.rmdir()
            else:
                path.unlink()

    def full(self) -> Sample:
        self.clean()
        return self.build()

    def edit(self, number: int) -> Sample:
        self.edited.write_text(self.text(number), encoding="utf-8")
        return self.build()


class Server:
    """One `gti_lsp` process with one open file."""

    def __init__(self, project: Project) -> None:
        self.project, self.buffer, self.version = project, b"", 0
        project.edited.write_text(project.original, encoding="utf-8")
        self.uri = project.edited.resolve().as_uri()
        self.errors = project.log.with_suffix(".lsp.log").open("wb")
        self.process = subprocess.Popen(
            [str(project.compiler.server)], cwd=project.directory, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=self.errors,
            env={**os.environ, **project.compiler.environment})
        self.send({"id": 1, "method": "initialize", "params": {
            "processId": None, "rootUri": project.directory.resolve().as_uri(),
            "capabilities": {}}})
        self.wait(lambda message: message.get("id") == 1)
        self.send({"method": "initialized", "params": {}})

    def send(self, message: dict) -> None:
        body = json.dumps({"jsonrpc": "2.0", **message}).encode()
        self.process.stdin.write(b"Content-Length: %d\r\n\r\n%s" % (len(body), body))
        self.process.stdin.flush()

    def message(self, deadline: float) -> dict:
        while True:
            end = self.buffer.find(b"\r\n\r\n")
            if end >= 0:
                length = next(int(line.split(b":")[1]) for line in
                              self.buffer[:end].split(b"\r\n")
                              if line.lower().startswith(b"content-length:"))
                if len(self.buffer) >= end + 4 + length:
                    body = self.buffer[end + 4:end + 4 + length]
                    self.buffer = self.buffer[end + 4 + length:]
                    return json.loads(body)
            ready, _, _ = select.select([self.process.stdout], [], [],
                                        max(0.0, deadline - time.monotonic()))
            chunk = os.read(self.process.stdout.fileno(), 1 << 16) if ready else b""
            if not chunk:
                raise MeasurementError(f"{self.project.compiler.server}: no reply")
            self.buffer += chunk

    def wait(self, wanted) -> dict:
        deadline = time.monotonic() + self.project.timeout
        while True:
            message = self.message(deadline)
            if wanted(message):
                return message
            if "method" in message and "id" in message:
                self.send({"id": message["id"], "result": None})

    def diagnostics(self, text: str) -> Sample:
        """Send one version of the file and wait for its diagnostics."""
        self.version += 1
        document = {"uri": self.uri, "version": self.version}
        before, start = own_usage(self.process.pid), time.perf_counter()
        if self.version == 1:
            self.send({"method": "textDocument/didOpen", "params": {"textDocument": {
                **document, "languageId": "gti", "text": text}}})
        else:
            self.send({"method": "textDocument/didChange", "params": {
                "textDocument": document, "contentChanges": [{"text": text}]}})
        reply = self.wait(lambda message: message.get("method") ==
                          "textDocument/publishDiagnostics"
                          and message["params"]["uri"] == self.uri
                          and message["params"].get("version") == self.version)
        wall = (time.perf_counter() - start) * 1000
        errors = [d for d in reply["params"]["diagnostics"] if d.get("severity", 1) == 1]
        if errors:
            raise MeasurementError(f"{self.project.entry['name']}: the editor reports "
                                   f"{errors[0].get('code')}: {errors[0].get('message')}")
        after = own_usage(self.process.pid)
        if not before or not after:
            return Sample(wall, wall)
        return Sample(wall, after[0] - before[0], after[1], after[2] - before[2])

    def close(self) -> None:
        self.process.kill()
        self.process.wait()
        self.errors.close()


# ---------------------------------------------------------------------------
# Functions of a chosen size.
# ---------------------------------------------------------------------------


def body(signature: str, before: list[str], repeated, after: list[str]):
    def source(count: int) -> str:
        return "\n".join(["import std.string;", "import std.vector;",
                          "std::string& pick<lifetime a>(std::string&<a> x, bool k) "
                          "{ if (k) { return x; } return x; }",
                          signature + " {", *before,
                          *(repeated(i) for i in range(count)), *after, "}",
                          "int main() { return 0; }", ""])
    return source


VIEWS = ["  mut std::vector<std::string_view> views{};"]
NAMES = "int f(std::vector<std::string>& names)"
DONE = ["  return int(views.size());"]

# name -> (source for a size, smaller size)
SHAPES = {
    # gti#1224
    "loops that store a view": (body(
        NAMES, VIEWS, lambda i:
        f"  for (std::string& s{i} : names) {{ views.push_back(s{i}.view()); }}", DONE), 20),
    "loops that only read": (body(
        NAMES, ["  mut int total = 0;"], lambda i:
        f"  for (std::string& s{i} : names) {{ total += int(s{i}.size()); }}",
        ["  return total;"]), 60),
    "branches that store a view": (body(
        NAMES, VIEWS, lambda i:
        f"  if (names.size() > {i}u64) {{ views.push_back(names[{i}u64].view()); }}",
        DONE), 200),
    "a very large straight function": (body(
        NAMES, VIEWS + ["  mut int total = 0;"], lambda i:
        f"  std::string& r{i} = pick(names[{i}u64], total > {i});\n"
        f"  mut int x{i} = int(r{i}.size());\n"
        f"  mut int& m{i} = x{i};\n"
        f"  m{i} += {i};\n"
        f"  total += x{i};\n"
        f"  views.push_back(r{i}.view());",
        ["  return total + int(views.size());"]), 100),
}


def generated_project(root: Path) -> dict:
    """A small project for a run without a configuration."""
    directory = root / "generated"
    (directory / "src").mkdir(parents=True)
    (directory / "gti.toml").write_text(
        'manifest-version = 1\n[package]\nname = "generated"\nversion = "0.1.0"\n'
        '[targets.generated]\nkind = "executable"\nroot = "src/main.gti"\n')
    functions = "\n".join(
        f"int count{i}(std::vector<std::string>& names) {{\n"
        "  mut std::vector<std::string_view> views{};\n"
        "  for (std::string& name : names) { views.push_back(name.view()); }\n"
        "  std::string& first = names[0u64];\n"
        f"  if (views.size() > {i}u64) {{ return int(first.size()); }}\n"
        "  return int(views.size());\n}" for i in range(60))
    calls = "\n".join(f"  total += count{i}(names);" for i in range(60))
    (directory / "src" / "main.gti").write_text(
        f"import std.string;\nimport std.vector;\n{functions}\nint main() {{\n"
        '  mut std::vector<std::string> names{};\n  names.push_back(std::string("a"));\n'
        f"  mut int total = 0;\n{calls}\n  return total * 0;\n}}\n")
    return {"name": "generated", "path": str(directory), "target": "generated",
            "edit": {"file": "src/main.gti", "old": "return total * 0;",
                     "new": "return (total + {n}) * 0;"}}


# ---------------------------------------------------------------------------
# Verdicts.
# ---------------------------------------------------------------------------


def median(samples: list[Sample], name: str) -> float | None:
    values = [getattr(sample, name) for sample in samples]
    return None if not values or None in values else statistics.median(values)


def spread(samples: list[Sample], name: str) -> float:
    """Half the range between the quartiles, relative to the median."""
    values = [getattr(sample, name) for sample in samples]
    if len(values) < 2 or None in values:
        return 0.0
    low, middle, high = statistics.quantiles(values, n=4, method="inclusive")
    return (high - low) / 2 / middle if middle else 0.0


def judge_ratio(ratio: float) -> str:
    return "stop" if ratio > STOP else "rework" if ratio > REWORK else "ok"


def judge_editor(ratio: float, added_ms: float) -> str:
    if ratio > STOP and added_ms > EDITOR_STOP_MS:
        return "stop"
    return "rework" if ratio > REWORK and added_ms > EDITOR_REWORK_MS else "ok"


def judge_growth(candidate: float, baseline: float) -> str:
    if candidate <= GROWTH_REWORK or (baseline > GROWTH_REWORK
                                      and candidate <= baseline * GROWTH_TOLERANCE):
        return "ok"
    return "stop" if candidate > GROWTH_STOP else "rework"


@dataclass
class Row:
    what: str
    metric: str
    baseline: float
    candidate: float | None
    ratio: float | None
    noise: float
    verdict: str = ""
    uncertain: bool = False
    note: str = ""


def compare(what: str, metric: str, samples: dict[str, list[Sample]],
            judge=judge_ratio, decides: bool = True) -> Row | None:
    base = median(samples["baseline"], metric)
    if base is None:
        return None
    noise = spread(samples["baseline"], metric)
    if "candidate" not in samples:
        return Row(what, metric, base, None, None, noise)
    new = median(samples["candidate"], metric)
    # Two compilers with no measurable cost do not differ.
    ratio = new / base if base else 1.0
    noise = (noise ** 2 + spread(samples["candidate"], metric) ** 2) ** 0.5
    row = Row(what, metric, base, new, ratio, noise)
    if decides:
        row.verdict = judge(ratio)
        row.uncertain = (judge(ratio * (1 + noise)) != row.verdict
                         or judge(ratio * (1 - noise)) != row.verdict)
        counted = [median(samples[label], "minstructions")
                   for label in ("baseline", "candidate")]
        if metric == "cpu_ms" and all(counted):
            other = counted[1] / counted[0]
            if judge(other) != row.verdict:
                row.uncertain = True
                row.note = f"instructions say {other:.2f}x"
    return row


def growth(samples: dict[int, list[Sample]], small: int, metric: str) -> float | None:
    """How many times longer the doubled function takes, without the fixed cost."""
    empty, one, two = (median(samples[size], metric) for size in (0, small, 2 * small))
    if None in (empty, one, two):
        return None
    if one - empty <= 0:
        raise MeasurementError("the function is too small to measure")
    return (two - empty) / (one - empty)


def growth_row(name: str, small: int, samples: dict[str, dict[int, list[Sample]]]) -> Row:
    values = {label: growth(sizes, small, "cpu_ms") for label, sizes in samples.items()}
    counted = {label: growth(sizes, small, "minstructions")
               for label, sizes in samples.items()}
    noise = max(spread(sizes[size], "cpu_ms") for sizes in samples.values()
                for size in (small, 2 * small))
    base, new = values["baseline"], values.get("candidate")
    row = Row(f"{name}, {small} to {2 * small}", "growth", base, new,
              new / base if new is not None else None, noise)
    if new is not None:
        row.verdict = judge_growth(new, base)
        row.uncertain = any(judge_growth(new * f, base) != row.verdict
                            for f in (1 + noise, 1 - noise))
        if None not in counted.values():
            row.note = "instructions grow {baseline:.2f}x and {candidate:.2f}x".format(**counted)
            if judge_growth(counted["candidate"], counted["baseline"]) != row.verdict:
                row.uncertain = True
    elif counted["baseline"] is not None:
        row.note = f"instructions grow {counted['baseline']:.2f}x"
    return row


def exit_status(rows: list[Row]) -> int:
    judged = [row for row in rows if row.verdict]
    worst = max((row.verdict for row in judged), key=VERDICTS.index, default="ok")
    if worst == "ok" and any(row.uncertain for row in judged):
        return UNCERTAIN_EXIT
    return EXIT[worst]


# ---------------------------------------------------------------------------
# Measurement.
# ---------------------------------------------------------------------------


def alternate(compilers: list[Compiler], runs: int, measure, warmup: bool = True):
    """Collect `runs` samples from each compiler, in a random order each time."""
    samples: dict[str, list[Sample]] = {c.label: [] for c in compilers}
    order = random.Random(21)
    for run in range(-1 if warmup else 0, runs):
        for compiler in order.sample(compilers, len(compilers)):
            sample = measure(compiler, run)
            if run >= 0:
                samples[compiler.label].append(sample)
    return samples


def measure_project(entry: dict, compilers: list[Compiler], root: Path, runs: int,
                    timeout: float, parts: set[str], record: dict) -> list[Row]:
    runs = min(runs, entry.get("runs", runs))
    projects = {c.label: Project(entry, root, c, timeout) for c in compilers}
    name, rows = entry["name"], []

    # The first build of all also builds native dependencies, so it is not counted.
    for project in projects.values():
        print(f"  {name}: first build with {project.compiler.label}", flush=True)
        project.build()
    if "full" in parts:
        full = alternate(compilers, runs, lambda c, run: projects[c.label].full(), False)
        record[f"{name}/full"] = full
        rows += [compare(f"{name}: full build", "cpu_ms", full),
                 compare(f"{name}: full build", "wall_ms", full, decides=False),
                 compare(f"{name}: full build", "minstructions", full, decides=False),
                 compare(f"{name}: peak memory", "peak_mb", full)]
    if not entry.get("edit"):
        return [row for row in rows if row]
    if "edit" in parts:
        edits = alternate(compilers, runs,
                          lambda c, run: projects[c.label].edit(run + 2))
        record[f"{name}/edit"] = edits
        rows += [compare(f"{name}: one-line edit", "cpu_ms", edits),
                 compare(f"{name}: one-line edit", "wall_ms", edits, decides=False),
                 compare(f"{name}: one-line edit", "minstructions", edits, decides=False),
                 compare(f"{name}: edit peak memory", "peak_mb", edits)]
    if "editor" in parts:
        servers = {}
        try:
            for compiler in compilers:
                servers[compiler.label] = Server(projects[compiler.label])
                servers[compiler.label].diagnostics(projects[compiler.label].original)
            editor = alternate(compilers, runs, lambda c, run: servers[c.label].diagnostics(
                projects[c.label].text(run + 1000)))
        finally:
            for server in servers.values():
                server.close()
        record[f"{name}/editor"] = editor
        base = median(editor["baseline"], "wall_ms")
        rows += [compare(f"{name}: editor diagnostics", "wall_ms", editor,
                         judge=lambda ratio: judge_editor(ratio, (ratio - 1) * base)),
                 compare(f"{name}: editor diagnostics", "cpu_ms", editor, decides=False),
                 compare(f"{name}: editor diagnostics", "minstructions", editor, decides=False)]
    return [row for row in rows if row]


def measure_shape(name: str, compilers: list[Compiler], root: Path, runs: int,
                  timeout: float, record: dict) -> list[Row]:
    source, small = SHAPES[name]
    slug = name.replace(" ", "-")
    sizes = (0, small, 2 * small)
    for size in sizes:
        (root / f"{slug}-{size}.gti").write_text(source(size))
    samples: dict[str, dict[int, list[Sample]]] = {c.label: {} for c in compilers}
    for size in sizes:
        taken = alternate(compilers, runs, lambda c, run: run_process(
            [str(c.path), f"{slug}-{size}.gti", "--emit-mir", "-o",
             f"{slug}-{size}-{c.label}.mir", *c.arguments],
            root, root / f"{slug}-{c.label}.log", timeout, c.environment), size == 0)
        for label, values in taken.items():
            samples[label][size] = values
    record[name] = {label: {str(k): v for k, v in sizes_.items()}
                    for label, sizes_ in samples.items()}
    doubled = {label: sizes_[2 * small] for label, sizes_ in samples.items()}
    rows = [growth_row(name, small, samples),
            compare(f"{name}, {2 * small}", "cpu_ms", doubled, decides=False),
            compare(f"{name}, {2 * small}", "peak_mb", doubled, decides=False)]
    return [row for row in rows if row]


UNITS = {"cpu_ms": "ms cpu", "wall_ms": "ms wall", "minstructions": "M instr",
         "peak_mb": "MB", "growth": "x"}


def show(rows: list[Row]) -> str:
    lines = [f"{'measurement':<48} {'':<8} {'baseline':>11} {'candidate':>11} "
             f"{'ratio':>6} {'noise':>6}  verdict"]
    for row in rows:
        digits = 2 if row.metric == "growth" else 0
        candidate = "" if row.candidate is None else f"{row.candidate:.{digits}f}"
        ratio = "" if row.ratio is None else f"{row.ratio:.2f}"
        verdict = row.verdict + ("?" if row.uncertain else "")
        lines.append(f"{row.what:<48} {UNITS[row.metric]:<8} {row.baseline:>11.{digits}f} "
                     f"{candidate:>11} {ratio:>6} {row.noise:>6.1%}  {verdict:<8}"
                     f"{row.note}".rstrip())
    return "\n".join(lines)


def version(compiler: Compiler) -> str:
    return subprocess.run([str(compiler.path), "--version"], capture_output=True,
                          text=True, check=True).stdout.strip()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--candidate", type=Path)
    for label in ("baseline", "candidate"):
        parser.add_argument(f"--{label}-arg", action="append", default=[],
                            help="extra compiler argument; write --%(dest)s=--flag")
        parser.add_argument(f"--{label}-env", action="append", default=[],
                            metavar="NAME=VALUE")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--project", action="append", help="only these projects")
    parser.add_argument("--part", action="append",
                        choices=("full", "edit", "editor", "scaling"))
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--timeout", type=float, default=3600.0)
    parser.add_argument("--output", type=Path, help="write every sample as JSON")
    parser.add_argument("--work", type=Path, help="directory for copies; removed afterwards")
    options = parser.parse_args()
    if options.runs < 1:
        parser.error("--runs must be positive")

    compilers = []
    for label in ("baseline", "candidate"):
        path = getattr(options, label)
        if path:
            compilers.append(Compiler(
                label, path.resolve(strict=True), getattr(options, f"{label}_arg"),
                dict(item.split("=", 1) for item in getattr(options, f"{label}_env"))))
    parts = set(options.part or ("full", "edit", "editor", "scaling"))
    report = {"machine": platform.platform(), "cpus": os.cpu_count(),
              "runs": options.runs, "load_before": os.getloadavg(),
              "compilers": {c.label: {"path": str(c.path), "version": version(c),
                                      "arguments": c.arguments, "environment": c.environment}
                            for c in compilers}}
    rows: list[Row] = []
    record: dict = {}
    if options.work:
        options.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="gti-budget-", dir=options.work) as scratch:
        root = Path(scratch)
        if parts - {"scaling"}:
            entries = (json.loads(options.config.read_text())["projects"] if options.config
                       else [generated_project(root)])
            if options.project:
                entries = [e for e in entries if e["name"] in options.project]
                if len(entries) != len(set(options.project)):
                    parser.error("--project names a project the configuration lacks")
            for entry in entries:
                rows += measure_project(entry, compilers, root, options.runs,
                                        options.timeout, parts, record)
        if "scaling" in parts:
            for name in SHAPES:
                print(f"  {name}", flush=True)
                rows += measure_shape(name, compilers, root, options.runs,
                                      options.timeout, record)
    report["load_after"] = os.getloadavg()
    if options.output:
        report["rows"] = [asdict(row) for row in rows]
        report["samples"] = record
        options.output.write_text(json.dumps(report, indent=1, default=asdict) + "\n")
    print("\n" + show(rows))
    print(f"\nload average {report['load_before'][0]:.1f} before, "
          f"{report['load_after'][0]:.1f} after, on {report['cpus']} CPUs")
    if len(compilers) == 1:
        return 0
    status = exit_status(rows)
    print({0: "ok", 2: "rework: change course", 3: "stop: ask the owner",
           4: "ok, but too close to a limit to be sure: run again"}[status])
    return status


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (MeasurementError, OSError, subprocess.SubprocessError) as error:
        print(f"borrow checker budget: {error}", file=sys.stderr)
        sys.exit(1)
