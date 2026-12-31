#!/usr/bin/env python3
"""Only completed, failing region cases are evidence that a mutation was detected."""

from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import re
import subprocess
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import region_check_breaks as checker
import region_scheme_breaks as schemes


class RegionBreakTest(unittest.TestCase):
    def check_both(self, result, expected):
        for module in (checker, schemes):
            with self.subTest(module=module.__name__), \
                    mock.patch.object(checker, "order", ["region_case"]), \
                    mock.patch.object(subprocess, "run") as run:
                if isinstance(result, Exception):
                    run.side_effect = result
                else:
                    run.return_value = result
                if expected is None:
                    with self.assertRaisesRegex(RuntimeError, "region_case"):
                        module.caught_by("unit", ["region_case"], 1)
                else:
                    self.assertEqual(module.caught_by("unit", ["region_case"], 1), expected)

    def test_normal_return(self):
        self.check_both(subprocess.CompletedProcess([], 0, b"PASS region_case\n"), [])
        # A case can return a count of failures.
        self.check_both(subprocess.CompletedProcess([], 3, b"detail\nFAIL region_case\n"),
                        ["region_case"])

    def test_incomplete_runs(self):
        self.check_both(subprocess.TimeoutExpired("unit", 30), None)
        for code, output in ((-11, b""), (127, b"missing library"), (1, b""),
                             (2, b"unknown case"), (77, b"FAIL region_case"),
                             (1, b"FAIL other_case"), (0, b"FAIL region_case"),
                             (1, b"PASS region_case"), (0, b"")):
            with self.subTest(status=code, output=output):
                self.check_both(subprocess.CompletedProcess([], code, output), None)

    def test_first_witness_after_complete_baseline(self):
        cases = ["region_algebra_join", "region_scheme_fixed_point"]
        with mock.patch.object(schemes, "fails", return_value=True) as run:
            self.assertEqual(schemes.caught_by("unit", cases, 0), cases)
            self.assertEqual(run.call_count, 2)
        with mock.patch.object(schemes, "fails", side_effect=[True, AssertionError]) as run:
            self.assertEqual(schemes.caught_by("unit", cases, 1), cases[:1])
            run.assert_called_once_with("unit", cases[0], 1)
        with mock.patch.object(schemes, "fails", side_effect=[False, True]):
            self.assertEqual(schemes.caught_by("unit", cases, 1), cases[1:])

    def test_qualification_needs_every_break(self):
        for caught, strict, expected in (([], False, 1), (["case"], True, 0),
                                         ([schemes.NOTHING_YET + "known"], False, 0),
                                         ([schemes.NOTHING_YET + "known"], True, 1)):
            args = ["breaks", "--build", ".", "--only", "1"]
            if strict:
                args.append("--strict")
            with self.subTest(caught=caught, strict=strict), redirect_stdout(StringIO()), \
                    mock.patch.object(sys, "argv", args), mock.patch.object(schemes, "build"), \
                    mock.patch.object(schemes, "caught_by", side_effect=[[], caught, []]):
                self.assertEqual(schemes.main(), expected)

    def test_a_tree_that_changes_proves_nothing(self):
        args = ["breaks", "--build", ".", "--only", "1"]
        for answers in ([["region_case"]], [[], ["region_case"], ["region_case"]]):
            with self.subTest(answers=answers), redirect_stdout(StringIO()), \
                    mock.patch.object(sys, "argv", args), mock.patch.object(schemes, "build"), \
                    mock.patch.object(schemes, "caught_by", side_effect=answers), \
                    self.assertRaisesRegex(SystemExit, "region_case"):
                schemes.main()

    def test_a_break_without_a_test_is_not_an_undetected_one(self):
        result = subprocess.CompletedProcess([], 0, b"PASS region_case\n", b"note\ngti-region-break 1\n")
        with mock.patch.object(schemes, "reached", set()), mock.patch.object(subprocess, "run", return_value=result):
            self.assertRegex(schemes.result_of(1, []), "NO TEST RUNS IT")
            schemes.caught_by("unit", ["region_case"], 0)
            self.assertRegex(schemes.result_of(1, []), "^NOT CAUGHT")
            self.assertRegex(schemes.result_of(2, []), "NO TEST RUNS IT")
            self.assertEqual(schemes.result_of(2, ["region_case"]), "region_case")

    def test_a_break_is_only_in_its_own_run(self):
        for module in (checker, schemes):
            name, path, anchor, _ = module.breaks[0]
            broken = [(name, path, anchor, "false")]
            with self.subTest(module=module.__name__), mock.patch.object(module, "breaks", broken), \
                    self.assertRaisesRegex(SystemExit, "in all the others"):
                module.broken_sources()

    def test_an_anchor_stands_exactly_once(self):
        for module in (checker, schemes):
            path = module.breaks[0][1].replace(".cpp|h", ".h")
            for anchor, reason in (("#include", "applies to [0-9]+ places"), ("no such text", "no longer applies")):
                with self.subTest(module=module.__name__, anchor=anchor), \
                        mock.patch.object(module, "breaks", [("name", path, anchor, "BROKEN")]), \
                        self.assertRaisesRegex(SystemExit, reason):
                    module.broken_sources()
            # An earlier break can write the text of a later one.
            first = module.breaks[0][2]
            twice = [("one", path, first, f"BROKEN {first} {first}"), ("two", path, first, "BROKEN")]
            with self.subTest(module=module.__name__), mock.patch.object(module, "breaks", twice), \
                    self.assertRaisesRegex(SystemExit, "two.*applies to 2 places"):
                module.broken_sources()
            module.broken_sources()

    def test_a_pattern_without_a_case_is_an_error(self):
        with mock.patch.object(schemes, "FILES", ["region_*.cpp", "no_such_file.cpp"]), \
                self.assertRaisesRegex(SystemExit, "no_such_file.cpp has no case"):
            schemes.unit_cases()

    def test_one_of_the_two_asks_each_case(self):
        every = re.compile(r"GTI_UNIT_TEST(?:_OWN_ENGINE)?\(\s*(region_\w+)")
        for path in (schemes.ROOT / "tests/unit").rglob("*.cpp"):
            text = path.read_text()
            asked = checker.CASE.findall(text) + schemes.CASE.findall(text)
            with self.subTest(path=path.name):
                self.assertEqual(sorted(case for case in asked if case.startswith("region_")),
                                 sorted(every.findall(text)))

    def test_a_skipped_case_is_named(self):
        cases = schemes.unit_cases()
        self.assertRegex(schemes.coverage_of(cases), "left to region_check_breaks.py, 0 skipped$")
        self.assertRegex(schemes.coverage_of(cases[1:]), f"1 skipped: {cases[0]}$")


if __name__ == "__main__":
    unittest.main()
