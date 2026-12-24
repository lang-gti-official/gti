#!/usr/bin/env python3
"""Check that the borrow checker budget reports a slow or failing compiler.

Stand-in compilers replace GTI, so these checks need no build. `selftest.py` runs
them.
"""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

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
        self.assertEqual(budget.judge_growth(2.9, 2.0), "ok")
        self.assertEqual(budget.judge_growth(3.5, 2.0), "rework")
        self.assertEqual(budget.judge_growth(4.5, 2.0), "stop")
        self.assertEqual(budget.judge_growth(7.9, 8.0), "ok")
        self.assertEqual(budget.judge_growth(9.0, 8.0), "stop")

    def test_medians_decide_and_an_outlier_does_not(self) -> None:
        row = budget.compare("x", "cpu_ms", {"baseline": samples(100, 100, 101, 100, 900),
                                             "candidate": samples(101, 100, 100, 700, 100)})
        self.assertEqual((row.verdict, row.uncertain), ("ok", False))

    def test_a_ratio_near_a_limit_is_uncertain(self) -> None:
        row = budget.compare("x", "cpu_ms", {"baseline": samples(90, 100, 110),
                                             "candidate": samples(110, 120, 130)})
        self.assertEqual((row.verdict, row.uncertain), ("ok", True))
        self.assertEqual(budget.exit_status([row]), budget.UNCERTAIN_EXIT)

    def test_instructions_contradict_cpu_time(self) -> None:
        row = budget.compare("x", "cpu_ms", {
            "baseline": samples(100, 100, instructions=10),
            "candidate": samples(100, 100, instructions=16)})
        self.assertTrue(row.uncertain)

    def test_the_worst_row_sets_the_status(self) -> None:
        def row(verdict):
            return budget.Row("x", "cpu_ms", 1, 1, 1, 0, verdict)
        self.assertEqual(budget.exit_status([row("ok"), row("ok")]), 0)
        self.assertEqual(budget.exit_status([row("ok"), row("rework")]), 2)
        self.assertEqual(budget.exit_status([row("stop"), row("rework")]), 3)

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

    def test_a_slow_candidate_is_reported(self) -> None:
        tools = {label: burn(self.root, label, f"import sys\nif 'build' in sys.argv: "
                             f"sum(range({count}))")
                 for label, count in (("baseline", 4_000_000), ("candidate", 20_000_000))}
        rows = budget.measure_project(
            {"name": "p", "path": str(self.project(tools["baseline"]).directory),
             "target": "t"}, list(tools.values()), Path(tempfile.mkdtemp(dir=self.root)),
            3, 60, {"full"}, {})
        self.assertEqual(rows[0].verdict, "stop")
        self.assertEqual(budget.exit_status(rows), 3)


if __name__ == "__main__":
    unittest.main()
