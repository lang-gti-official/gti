"""Checks borrow_reports.py with stand-in compilers.

The tool must fail for a checker that accepts everything and for one that rejects
everything, and must not let a listed gap hide a change.
"""

import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_reports as tool
from debug.rust_borrow_comparison import Verdict

# Answers as told by the first argument; `prove` also prints which checker ran.
STAND_IN = """#!/usr/bin/env python3
import pathlib, sys
mode, arguments = sys.argv[1], sys.argv[2:]
print("borrow checker: new" if "--prove" in arguments else "")
if mode in ("GTI-S2017", "GTI-B0001", "GTI-S2003"):
    print(f"error[{mode}]: no")
    sys.exit(1)
target = arguments[arguments.index("-o") + 1]
if target != "/dev/null":
    pathlib.Path(target).write_text(f"#!/bin/sh\\nexit {3 if mode == 'wrong' else 0}\\n")
    pathlib.Path(target).chmod(0o755)
"""


class DataTest(unittest.TestCase):
    def test_every_file_belongs_to_an_entry(self):
        entries = tool.load()
        programs = {entry.program for entry in entries}
        rust = {entry.rust_file for entry in entries if "verdict" in entry.rust}
        for folder, pattern, known in ((tool.RIGHT_TODAY, "*.gti", programs),
                                       (tool.DATA, "**/*.gti", programs),
                                       (tool.DATA, "**/*.rs", rust)):
            self.assertEqual({p for p in folder.glob(pattern)} - known, set())
        self.assertEqual({path for path in rust if not path.exists()}, set())

    def test_known_gaps_are_where_the_programs_are(self):
        known = tool.gaps("current")
        for entry in tool.reported():
            self.assertEqual(entry.program.parent.name == "gaps", entry.name in known, entry.name)
        for name, gap in known.items():
            self.assertTrue(gap["report"], name)

    def test_reports_covered_elsewhere_name_an_existing_test(self):
        for item in json.loads((tool.DATA / "elsewhere.json").read_text()):
            self.assertTrue(item["reason"])
            for test in item["tests"]:
                self.assertTrue((tool.ROOT / test).exists(), test)

    def test_a_reviewer_may_add_programs(self):
        with tempfile.TemporaryDirectory() as folder:
            Path(folder, "lc99_new.gti").write_text(
                "// RULE: LC-99\n// EXPECT: reject\n// WHY: new.\nint main() { return 0; }\n")
            entry, = tool.reviewed(Path(folder))
        self.assertEqual((entry.expect, entry.report), ("reject", "RFC 0021 LC-99"))


class CheckTest(unittest.TestCase):
    def entry(self, name="a", expect="reject", **kwargs):
        kwargs.setdefault("rust", {"none": "no equivalent"})
        return tool.Entry(name, expect, "why", Path(f"{name}.gti"), **kwargs)

    def test_a_rejected_program_needs_a_valid_pair(self):
        good = self.entry("b", "accept")
        tool.check([self.entry(pair="b"), good])
        for pair in (None, "missing", "a"):
            with self.assertRaisesRegex(ValueError, "valid pair"):
                tool.check([self.entry(pair=pair), good])

    def test_a_verdict_unlike_rustc_needs_a_reason(self):
        with self.assertRaisesRegex(ValueError, "differs"):
            tool.check([self.entry(expect="accept", rust={"verdict": "reject"})])
        tool.check([self.entry(expect="accept", rust={"verdict": "reject"}, differs="LC-5")])
        with self.assertRaisesRegex(ValueError, "differs"):
            tool.check([self.entry(expect="accept", rust={"verdict": "accept"}, differs="x")])

    def test_only_a_borrow_diagnostic_rejects(self):
        def got(kind, reported=(), status=0, **kwargs):
            return tool.result(self.entry(**kwargs), Verdict(kind, list(reported)), status)
        self.assertEqual(got("reject", ["GTI-S2017"]), "reject")
        self.assertEqual(got("ice", ["GTI-B0001"]), "ice")
        self.assertEqual(got("other", ["GTI-S2003"]), "other")
        self.assertEqual(got("other", ["GTI-S2019"], codes=["GTI-S2019"]), "reject")
        self.assertEqual(got("accept", status=3, expect="accept"), tool.WRONG_RESULT)

    def test_the_new_checker_is_read_from_its_own_report(self):
        def got(mir, rejected, unsupported):
            return tool.shadow_verdict(
                f"region-check summary: mir={mir} checked=2 accepted=0 rejected=9 unsupported=9\n"
                f"region-check total: bodies=2 accepted=1 rejected={rejected} "
                f"unsupported={unsupported} checks=2\nerror[GTI-S2017]: today's checker\n").kind
        self.assertEqual(got("yes", 0, 0), "accept")
        self.assertEqual(got("yes", 1, 1), "reject")
        self.assertEqual(got("yes", 0, 1), tool.UNSUPPORTED)
        self.assertEqual(got("no", 0, 0), tool.NOT_REACHED)
        self.assertIsNone(tool.shadow_verdict("Diagnostics: 0 errors"))

    def test_a_rejection_shared_with_the_valid_pair_is_pointed_out(self):
        entries = [self.entry(pair="b"), self.entry("b", "accept")]
        both = tool.undiscriminating
        self.assertEqual(both(entries, {"a": "reject", "b": "reject"}), ["a"])
        self.assertEqual(both(entries, {"a": "reject", "b": "accept"}), [])

    def test_a_listed_gap_hides_nothing_else(self):
        entries = [self.entry()]
        def problems(got, gap=None):
            known = {"a": {"name": "a", "got": gap}} if gap else {}
            return [f.problem for f in tool.judge(entries, {"a": got}, known)]
        self.assertEqual(problems("reject"), [])
        self.assertIn("must be rejected", problems("accept")[0])
        self.assertEqual(problems("accept", "accept"), [])
        self.assertIn("changed from ice", problems("accept", "ice")[0])
        self.assertIn("is right now", problems("reject", "accept")[0])


class RunTest(unittest.TestCase):
    """Runs the whole command over a few entries."""

    def run_tool(self, mode, *options, gaps=()):
        only = [option for name in ("i46_*", "i68_*") for option in ("--only", name)]
        listed = {name: {"name": name, "got": got} for name, got in gaps}
        with tempfile.TemporaryDirectory() as folder:
            compiler = Path(folder, "gti")
            compiler.write_text(STAND_IN)
            compiler.chmod(0o755)
            output = io.StringIO()
            # The stand-in reads its mode where the tool puts the source file.
            invoke = tool.invoke
            with mock.patch.object(tool, "gaps", lambda _: listed), \
                    mock.patch.object(tool, "invoke", lambda command, cwd: invoke(
                        [command[0], mode, *command[1:]] if command[0] == str(compiler.resolve())
                        else command, cwd)), contextlib.redirect_stdout(output):
                status = tool.main(["run", "--compiler", str(compiler), *only, *options])
        return status, output.getvalue()

    def names(self, expect):
        return [e.name for e in tool.reported()
                if e.name.startswith(("i46_", "i68_")) and e.expect == expect]

    def test_accepting_everything_fails(self):
        status, output = self.run_tool("accept")
        self.assertEqual((status, output.count("FAIL")), (1, len(self.names("reject"))))

    def test_rejecting_everything_fails(self):
        status, output = self.run_tool("GTI-S2017")
        self.assertEqual((status, output.count("FAIL")), (1, len(self.names("accept"))))

    def test_crashing_and_other_errors_reject_nothing(self):
        every = len(self.names("accept")) + len(self.names("reject"))
        for mode in ("GTI-B0001", "GTI-S2003"):
            status, output = self.run_tool(mode)
            self.assertEqual((status, output.count("FAIL")), (1, every))

    def test_listed_gaps_pass_and_stale_ones_fail(self):
        gaps = [(name, "accept") for name in self.names("reject")]
        self.assertEqual(self.run_tool("accept", gaps=gaps)[0], 0)
        status, output = self.run_tool("GTI-S2017", gaps=gaps)
        self.assertEqual(status, 1)
        self.assertIn("is right now", output)

    def test_a_valid_program_must_run_correctly(self):
        gaps = [(name, "accept") for name in self.names("reject")]
        status, output = self.run_tool("wrong", gaps=gaps)
        self.assertEqual(status, 1)
        self.assertEqual(output.count("got: wrong result"), len(self.names("accept")))

    def test_a_gap_without_an_entry_is_an_error(self):
        with self.assertRaisesRegex(ValueError, "names no entry"):
            self.run_tool("accept", gaps=[("removed", "accept")])

    def test_another_checker_must_prove_that_it_ran(self):
        with self.assertRaisesRegex(ValueError, "needs --proof"):
            self.run_tool("accept", "--checker", "new")
        chosen = ("--checker", "new", "--proof", "checker: new")
        with self.assertRaisesRegex(ValueError, "lacks"):
            self.run_tool("accept", *chosen, "--compiler-arg=--proev")
        gaps = [(name, "accept") for name in self.names("reject")]
        status, _ = self.run_tool("accept", *chosen, "--compiler-arg=--prove", gaps=gaps)
        self.assertEqual(status, 0)


if __name__ == "__main__":
    unittest.main()
