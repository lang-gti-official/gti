#!/usr/bin/env python3
"""Check that the borrow checker budget reports a slow or failing compiler.

Stand-in compilers replace GTI, so these checks need no build. `selftest.py` runs
them.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_checker_budget as budget


def samples(*values: float, instructions: float | None = None) -> list[budget.Sample]:
    return [budget.Sample(v, v, v, instructions) for v in values]


def burn(directory: Path, name: str, text: str) -> budget.Compiler:
    path = directory / name
    path.write_text(f"#!{sys.executable}\n{text}\n")
    path.chmod(0o755)
    return budget.Compiler(name, path)


class VerdictTest(unittest.TestCase):
    def test_limits_of_a_ratio(self) -> None:
        self.assertEqual([budget.judge_ratio(r) for r in (0.5, 1.25, 1.26, 1.5, 1.51)],
                         ["ok", "ok", "rework", "rework", "stop"])

    def test_editor_needs_both_the_share_and_the_milliseconds(self) -> None:
        self.assertEqual(budget.judge_editor(2.0, 40), "ok")
        self.assertEqual(budget.judge_editor(1.1, 400), "ok")
        self.assertEqual(budget.judge_editor(1.3, 60), "rework")
        self.assertEqual(budget.judge_editor(2.0, 60), "rework")
        self.assertEqual(budget.judge_editor(2.0, 101), "stop")

    def test_growth_may_match_a_baseline_that_is_already_over(self) -> None:
        self.assertEqual(budget.judge_growth(2.9, 2.0, 1.02), "ok")
        self.assertEqual(budget.judge_growth(3.5, 2.0, 1.02), "rework")
        self.assertEqual(budget.judge_growth(4.5, 2.0, 1.02), "stop")
        self.assertEqual(budget.judge_growth(7.9, 8.0, 1.02), "ok")
        self.assertEqual(budget.judge_growth(9.0, 8.0, 1.02), "stop")

    def test_medians_decide_and_an_outlier_does_not(self) -> None:
        row = budget.compare("x", "cpu_ms", {"baseline": samples(100, 100, 101, 100, 900),
                                             "candidate": samples(101, 100, 100, 700, 100)},
                             covers="x")
        self.assertEqual((row.verdict, row.uncertain), ("ok", False))

    def test_a_ratio_near_a_limit_is_uncertain(self) -> None:
        row = budget.compare("x", "cpu_ms", {"baseline": samples(90, 90, 100, 110, 110),
                                             "candidate": samples(110, 110, 120, 130, 130)},
                             covers="x")
        self.assertEqual((row.verdict, row.uncertain), ("ok", True))
        self.assertEqual(budget.exit_status([row], []), budget.UNCERTAIN_EXIT)

    def test_few_samples_are_never_certain(self) -> None:
        for runs, uncertain in ((1, True), (4, True), (5, False)):
            taken = {"baseline": samples(*[100] * runs, instructions=10),
                     "candidate": samples(*[101] * runs, instructions=10)}
            row = budget.compare("x", "cpu_ms", taken, covers="x")
            self.assertEqual((row.verdict, row.uncertain), ("ok", uncertain), runs)
            sizes = {label: {size: samples(*[100 + size] * runs) for size in (0, 10, 20)}
                     for label in taken}
            self.assertEqual(budget.growth_row("x", 10, sizes).uncertain, uncertain, runs)

    def test_instructions_contradict_cpu_time(self) -> None:
        taken = {"baseline": samples(*[100] * 5, instructions=10),
                 "candidate": samples(*[100] * 5, instructions=16)}
        cpu, _, counted = budget.cost_rows("x", taken, "x", loaded=False)
        self.assertEqual((cpu.verdict, cpu.uncertain, counted.verdict), ("ok", True, ""))

    def test_under_load_instructions_decide_and_time_alone_is_uncertain(self) -> None:
        taken = {"baseline": samples(*[100] * 5, instructions=10),
                 "candidate": samples(*[100] * 5, instructions=16)}
        cpu, _, counted = budget.cost_rows("x", taken, "x", loaded=True)
        self.assertEqual((cpu.verdict, counted.verdict, counted.uncertain), ("", "stop", False))
        self.assertIn("loaded", counted.note)
        cpu, _, _ = budget.cost_rows("x", {k: samples(*[100] * 5) for k in taken}, "x", True)
        self.assertEqual((cpu.verdict, cpu.uncertain), ("ok", True))

    def test_growth_is_decided_by_instructions_with_a_small_allowance(self) -> None:
        def sizes(doubled, counted):
            return {0: samples(*[0.0] * 5, instructions=0 if counted else None),
                    10: samples(*[100.0] * 5, instructions=100 if counted else None),
                    20: samples(*[doubled] * 5, instructions=doubled if counted else None)}
        for counted, verdict in ((True, "stop"), (False, "ok")):
            row = budget.growth_row("x", 10, {"baseline": sizes(500.0, counted),
                                              "candidate": sizes(520.0, counted)})
            self.assertEqual(row.verdict, verdict)

    def test_the_worst_row_sets_the_status(self) -> None:
        def row(verdict):
            return budget.Row("x", "cpu_ms", 1, 1, 1, 0, verdict)
        self.assertEqual(budget.exit_status([row("ok"), row("ok")], []), 0)
        self.assertEqual(budget.exit_status([row("ok"), row("rework")], ["y"]), 2)
        self.assertEqual(budget.exit_status([row("stop"), row("rework")], []), 3)
        self.assertEqual(budget.exit_status([row("ok")], ["y"]), budget.INCOMPLETE_EXIT)

    def test_growth_leaves_out_the_fixed_cost(self) -> None:
        sizes = {0: samples(100), 10: samples(110), 20: samples(180)}
        self.assertEqual(budget.growth(sizes, 10, "cpu_ms"), 8.0)
        row = budget.growth_row("x", 10, {
            "baseline": {0: samples(100), 10: samples(110), 20: samples(120)},
            "candidate": sizes})
        self.assertEqual(row.verdict, "stop")

    def test_shapes_grow_with_their_size(self) -> None:
        for name, (source, small) in budget.SHAPES.items():
            lines = [source(size).count("\n") for size in (0, small, 2 * small)]
            self.assertEqual(lines[2] - lines[1], lines[1] - lines[0], name)
            self.assertGreater(lines[1], lines[0], name)


class MeasurementTest(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory(prefix="gti-budget-selftest-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)

    def run_text(self, text: str, timeout: float = 60) -> budget.Sample:
        compiler = burn(self.root, "tool", text)
        return budget.run_process([str(compiler.path)], self.root, self.root / "log",
                                  timeout, {})

    def test_a_failing_compiler_is_an_error_and_not_a_fast_one(self) -> None:
        with self.assertRaisesRegex(budget.MeasurementError, "GTI-B0001"):
            self.run_text("print('GTI-B0001'); raise SystemExit(1)")

    def test_a_hanging_compiler_is_an_error(self) -> None:
        with self.assertRaisesRegex(budget.MeasurementError, "no result"):
            self.run_text("import time; time.sleep(60)", timeout=0.5)

    @unittest.skipUnless(sys.platform == "darwin", "needs per-process accounting")
    def test_children_are_not_counted(self) -> None:
        loop = "sum(range(20_000_000))"
        own = self.run_text(loop)
        child = self.run_text(f"import subprocess, sys\n"
                              f"subprocess.run([sys.executable, '-c', '{loop}'], check=True)")
        self.assertGreater(own.minstructions, 4 * child.minstructions)

    def project(self, compiler: budget.Compiler, **changes) -> budget.Project:
        source = self.root / "source"
        if not source.exists():
            (source / "src").mkdir(parents=True)
            (source / "build" / "gti").mkdir(parents=True)
            (source / "src" / "main.gti").write_text("return 0;\n")
        return budget.Project({"name": "p", "path": str(source), "target": "t",
                               "edit": {"file": "src/main.gti", "old": "return 0;",
                                        "new": "return {n};"}, **changes},
                              self.root, compiler, 60)

    def test_an_edit_changes_only_the_copy_and_differs_each_time(self) -> None:
        seen = self.root / "seen"
        tool = burn(self.root, "tool", "import pathlib\n"
                    f"f = open({str(seen)!r}, 'a')\n"
                    "f.write(pathlib.Path('src/main.gti').read_text())")
        project = self.project(tool)
        project.edit(1)
        project.edit(2)
        self.assertEqual(seen.read_text(), "return 1;\nreturn 2;\n")
        self.assertEqual((self.root / "source/src/main.gti").read_text(), "return 0;\n")

    def test_an_edit_that_never_changes_is_refused(self) -> None:
        tool = burn(self.root, "tool", "")
        with self.assertRaisesRegex(budget.MeasurementError, "needs"):
            self.project(tool, edit={"file": "src/main.gti", "old": "return 0;",
                                     "new": "return 1;"})

    def test_a_clean_build_removes_all_but_the_kept_products(self) -> None:
        project = self.project(burn(self.root, "tool", ""), keep=["build/gti/native"])
        for name in ("cache/a", "native/deep/b", "dev/c"):
            path = project.directory / "build/gti" / name
            path.parent.mkdir(parents=True)
            path.write_text("")
        project.clean()
        left = [str(p.relative_to(project.directory / "build/gti"))
                for p in (project.directory / "build/gti").rglob("*") if p.is_file()]
        self.assertEqual(left, ["native/deep/b"])

    def test_the_editor_row_waits_for_its_own_version_and_refuses_errors(self) -> None:
        # Replies first with the diagnostics of an older version, then late with its own.
        (self.root / "gti_lsp").write_text(f"""#!{sys.executable}
import json, sys, time
def send(message):
    body = json.dumps(message).encode()
    sys.stdout.buffer.write(b"Content-Length: %d\\r\\n\\r\\n%s" % (len(body), body))
    sys.stdout.buffer.flush()
while True:
    size = int(sys.stdin.buffer.readline().split(b":")[1])
    sys.stdin.buffer.readline()
    message = json.loads(sys.stdin.buffer.read(size))
    if "id" in message:
        send({{"id": message["id"], "result": {{}}}})
    if "textDocument" not in message.get("params", {{}}):
        continue
    document = message["params"]["textDocument"]
    text = document.get("text") or message["params"]["contentChanges"][0]["text"]
    found = [{{"severity": 1, "code": "GTI-S2017", "message": ""}}] if "9" in text else []
    for version, wait in ((document["version"] - 1, 0), (document["version"], 0.2)):
        time.sleep(wait)
        send({{"method": "textDocument/publishDiagnostics", "params": {{
            "uri": document["uri"], "version": version, "diagnostics": found}}}})
""")
        (self.root / "gti_lsp").chmod(0o755)
        project = self.project(burn(self.root, "tool", ""))
        server = budget.Server(project)
        self.addCleanup(server.close)
        self.assertGreater(server.diagnostics(project.original).wall_ms, 190)
        self.assertGreater(server.diagnostics(project.text(1)).wall_ms, 190)
        with self.assertRaisesRegex(budget.MeasurementError, "GTI-S2017"):
            server.diagnostics(project.text(9))
        project.compiler.proof, project.compiler.proven = re.compile("checker: new"), True
        with self.assertRaisesRegex(budget.MeasurementError, "gti_lsp: the .* output lacks"):
            server.diagnostics(project.text(1))

    def test_a_slow_candidate_is_reported(self) -> None:
        tools = {label: burn(self.root, label, f"import sys\nif 'build' in sys.argv: "
                             f"sum(range({count}))")
                 for label, count in (("baseline", 4_000_000), ("candidate", 20_000_000))}
        rows = budget.measure_project(
            {"name": "p", "path": str(self.project(tools["baseline"]).directory),
             "target": "t"}, list(tools.values()), Path(tempfile.mkdtemp(dir=self.root)),
            3, 60, {"full"}, {})
        self.assertIn("stop", [row.verdict for row in rows if row.what == "p: full build"])
        self.assertEqual(budget.exit_status(rows, []), 3)


class CommandTest(unittest.TestCase):
    """The whole tool, with compilers whose cost follows the size of the file."""

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory(prefix="gti-budget-selftest-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        (self.root / "source" / "build" / "gti").mkdir(parents=True)
        shape = (lambda count: "x\n" * count, 100)
        for name, value in (("SHAPES", {"lines": shape}),
                            ("overloaded", lambda: sys.platform == "darwin")):
            patch = mock.patch.object(budget, name, value)
            patch.start()
            self.addCleanup(patch.stop)

    def compiler(self, name: str, each_line: int = 20_000, extra: str = "") -> str:
        return str(burn(self.root, name, f"""import sys
file = sys.argv[1]
lines = open(file).read().count("x") if file.endswith(".gti") else 0
sum(range(2_000_000 + lines * {each_line}))
{extra}""").path)

    def run_tool(self, *arguments: str, projects: tuple = ("p",),
                 commit: str = budget.BASELINE_COMMIT) -> tuple[int, str]:
        config = self.root / "config.json"
        config.write_text(json.dumps({"projects": [
            {"name": name, "path": str(self.root / "source"), "target": "t"}
            for name in projects]}))
        output = io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            status = budget.main(["--config", str(config), "--work", str(self.root / "work"),
                                  "--runs", "5", "--baseline-commit", commit, *arguments])
        return status, output.getvalue()

    def test_measuring_nothing_is_an_error(self) -> None:
        pair = ("--baseline", self.compiler("old"), "--candidate", self.compiler("new", extra="#"))
        with self.assertRaisesRegex(budget.MeasurementError, "no project"):
            self.run_tool(*pair, projects=())
        with self.assertRaisesRegex(budget.MeasurementError, "no budget row"):
            self.run_tool(*pair, "--part", "edit")

    def test_ok_needs_every_row_or_a_waiver(self) -> None:
        pair = ("--baseline", self.compiler("old"), "--candidate", self.compiler("new", extra="#"))
        status, text = self.run_tool(*pair)
        self.assertEqual(status, budget.INCOMPLETE_EXIT, text)
        self.assertIn("NOT MEASURED: p: one-line edit, p: editor diagnostics", text)
        status, text = self.run_tool(*pair, "--waive", "one-line edit",
                                     "--waive", "p: editor diagnostics")
        self.assertIn(status, (0, budget.UNCERTAIN_EXIT), text)
        self.assertIn("waived by the caller: p: one-line edit, p: editor diagnostics", text)
        self.assertIn("measured: p: full build, p: peak memory, doubled function", text)

    def test_a_waiver_names_only_unmeasured_rows(self) -> None:
        with self.assertRaisesRegex(budget.MeasurementError, "no unmeasured row: ful build"):
            budget.apply_waivers(["p: full build"], ["ful build"])
        self.assertEqual(budget.apply_waivers(["p: full build", "q: full build"], ["p"]),
                         (["q: full build"], ["p: full build"]))

    def test_an_unselected_project_is_missing(self) -> None:
        self.assertEqual(budget.required_rows(["p", "q"]),
                         [f"{p}: {row}" for p in "pq" for row in budget.PROJECT_ROWS]
                         + ["doubled function"])

    def test_the_same_growth_at_three_times_the_cost_stops(self) -> None:
        compilers = [budget.Compiler("baseline", Path(self.compiler("old"))),
                     budget.Compiler("candidate", Path(self.compiler("new", 60_000)))]
        rows = budget.measure_shape("lines", compilers, self.root, 5, 60, {})
        self.assertEqual(rows[0].verdict, "ok")
        self.assertEqual(budget.exit_status(rows, []), 3)

    def test_a_checker_behind_a_flag_needs_proof(self) -> None:
        old = self.compiler("old", extra="if '--new' in sys.argv: print('checker: new')")
        pair = ("--baseline", old, "--candidate", old)
        with self.assertRaisesRegex(budget.MeasurementError, "--candidate-proof"):
            self.run_tool(*pair, "--candidate-arg=--new")
        with self.assertRaisesRegex(budget.MeasurementError, "candidate output lacks"):
            self.run_tool(*pair, "--candidate-arg=--nwe", "--candidate-proof", "checker: new")
        with self.assertRaisesRegex(budget.MeasurementError, "baseline output also has"):
            self.run_tool(*pair, "--candidate-arg=--new", "--candidate-proof", "x?")
        status, text = self.run_tool(*pair, "--candidate-arg=--new",
                                     "--candidate-proof", "checker: new")
        self.assertEqual(status, budget.INCOMPLETE_EXIT, text)
        self.assertIn("arguments ['--new']", text)

    def test_the_new_checker_must_judge_every_run(self) -> None:
        def report(**changes) -> str:
            n = {"program": 2, "skipped-empty": 0, "skipped-startup": 0, "bodies": 2, "accepted": 2, "rejected": 0, "unsupported": 0, **changes}
            return ("region-check summary: mir=yes checked=2 "
                    f"accepted={n['accepted']} rejected=0 unsupported={n['unsupported']}\n"
                    + "region-check body f [3 1]: unsupported points=1\n" * n["unsupported"]
                    + "region-check total: " + " ".join(f"{k}={v}" for k, v in n.items())
                    + " verify-us=1\n")
        chosen = ("--candidate-env", "GTI_REGION_CHECK=1", "--candidate-proof", "region-check",
                  "--waive", "one-line edit", "--waive", "editor diagnostics")
        def outcome(text: str) -> tuple[int, str]:
            tool = self.compiler("old", extra="import os\nif 'GTI_REGION_CHECK' in os.environ: "
                                 f"print({text!r}, end='')")
            return self.run_tool("--baseline", tool, "--candidate", tool, *chosen)
        # Something proves that the flag worked, but nothing was judged.
        for text in ("region-check summary: mir=yes\n", report(bodies=3), report().upper()
                     .replace("REGION-CHECK", "region-check"),
                     report()[:report().index("region-check total")]):
            with self.assertRaisesRegex(budget.MeasurementError, "did not judge it"):
                outcome(text)
        status, text = outcome(report())
        self.assertNotIn("unsupported", text)
        self.assertIn(status, (0, budget.UNCERTAIN_EXIT))
        status, text = outcome(report(accepted=1, unsupported=1))
        self.assertIn("up to 50.0% of the bodies were unsupported", text)
        self.assertEqual(status, budget.UNCERTAIN_EXIT)

    def test_a_compiler_compared_with_itself_gets_no_verdict(self) -> None:
        old = self.compiler("old")
        status, text = self.run_tool("--baseline", old, "--candidate", old)
        self.assertEqual(status, budget.SELF_EXIT)
        self.assertIn("compared with itself", text.splitlines()[-1])

    def test_a_verdict_needs_the_pinned_baseline(self) -> None:
        pair = ("--baseline", self.compiler("old"), "--candidate", self.compiler("new", extra="#"))
        for commit in ("", "97edb", "0123456789"):
            with self.assertRaises(SystemExit) as stop:
                self.run_tool(*pair, commit=commit)
            self.assertEqual(stop.exception.code, 1)

    def test_a_wrong_command_line_is_not_a_verdict(self) -> None:
        for arguments in ((), ("--baseline", "gti", "--unknown"),
                          ("--baseline", "gti", "--runs", "x")):
            with self.assertRaises(SystemExit) as stop, \
                    contextlib.redirect_stderr(io.StringIO()):
                budget.main([*arguments])
            self.assertEqual(stop.exception.code, 1)


if __name__ == "__main__":
    unittest.main()
