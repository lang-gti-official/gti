#!/usr/bin/env python3
"""Only completed, failing region cases are evidence that a mutation was detected."""

from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import region_check_breaks as checker
import region_scheme_breaks as schemes


class RegionBreakTest(unittest.TestCase):
    def ask(self, result, expected):
        with mock.patch.object(subprocess, "run") as run:
            if isinstance(result, Exception):
                run.side_effect = result
            else:
                run.return_value = result
            verdict, case = schemes.ask("unit", ["region_case"], 1, 1)
            self.assertEqual(verdict, expected)
            self.assertIn("region_case" if expected != schemes.MISSED else "", case)
            environment = run.call_args.kwargs["env"]
            self.assertEqual((environment["GTI_REGION_BREAK"], environment["GTI_NATIVE_BORROW_CHECK"]), ("1", "1"))

    def test_normal_return(self):
        self.ask(subprocess.CompletedProcess([], 0, b"PASS region_case\n", b""), schemes.MISSED)
        # A case can return a count of failures.
        self.ask(subprocess.CompletedProcess([], 3, b"detail\nFAIL region_case\n", b""), schemes.CAUGHT)

    def test_incomplete_runs(self):
        self.ask(subprocess.TimeoutExpired("unit", 30), schemes.SILENT)
        for code, output in ((-11, b""), (127, b"missing library"), (1, b""),
                             (2, b"unknown case"), (77, b"FAIL region_case"),
                             (1, b"FAIL other_case"), (0, b"FAIL region_case"),
                             (1, b"PASS region_case"), (0, b""),
                             (-11, b"FAIL region_case"), (1, b"FAIL region_case\nmore")):
            with self.subTest(status=code, output=output):
                self.ask(subprocess.CompletedProcess([], code, output, b""), schemes.SILENT)

    def answers(self, table):
        """A stand-in for `fails`. The table has the case, the breaks and the mode."""
        def fails(binary, case, numbers, mode, timeout=180):
            answer = table.get((case, tuple(numbers), mode), False)
            if answer is None:
                raise RuntimeError(f"{case}: status 1 without its end line")
            return case if answer else None
        return mock.patch.object(schemes, "fails", side_effect=fails)

    def run_main(self, table, pairs=(), known=None, options=(), cases=("region_a", "region_b")):
        """Runs `main` for breaks one and two. Returns the status, the output and the results."""
        breaks = [("one", "file", "", ""), ("two", "file", "", "")]
        with tempfile.TemporaryDirectory() as directory:
            results = Path(directory) / "results.tsv"
            args = ["breaks", "--build", ".", "--results", str(results), *options]
            output = StringIO()
            with redirect_stdout(output), self.answers(table), mock.patch.object(sys, "argv", args), \
                    mock.patch.object(schemes, "build"), \
                    mock.patch.object(schemes, "unit_cases", return_value=list(cases)), \
                    mock.patch.object(schemes, "coverage_of", return_value=""), \
                    mock.patch.object(schemes, "reached", {1, 2}), \
                    mock.patch.object(schemes, "breaks", breaks), \
                    mock.patch.object(schemes, "pairs", list(pairs)), \
                    mock.patch.object(schemes, "known", known or {}):
                status = schemes.main()
            rows = [line.split("\t") for line in results.read_text().splitlines() if not line.startswith("#")]
        return status, output.getvalue(), rows

    CAUGHT_TWO = {("region_b", (2,), 0): True, ("region_b", (2,), 1): True}

    def test_a_break_counts_only_if_both_modes_notice_it(self):
        both = {("region_a", (1,), 0): True, ("region_a", (1,), 1): True, **self.CAUGHT_TWO}
        status, output, rows = self.run_main(both)
        self.assertEqual(status, 0)
        self.assertIn("2 caught in both modes", output)
        self.assertEqual(rows, [["1", "0", "caught", "region_a", "one"], ["1", "1", "caught", "region_a", "one"],
                                ["2", "0", "caught", "region_b", "two"], ["2", "1", "caught", "region_b", "two"]])
        for mode, other in ((0, 1), (1, 0)):
            with self.subTest(only=mode):
                status, output, rows = self.run_main({("region_a", (1,), mode): True, **self.CAUGHT_TWO})
                self.assertEqual(status, 1)
                self.assertIn(f"NOT CAUGHT in both modes: mode 0 {'caught (region_a)' if mode == 0 else 'not caught'}", output)
                self.assertIn(["1", str(other), "not caught", "", "one"], rows)
                self.assertIn("1 caught in both modes", output)

    def test_a_missing_end_line_is_no_answer(self):
        silent = {("region_a", (1,), 0): None, ("region_a", (1,), 1): None, **self.CAUGHT_TWO}
        # A known reason does not excuse it either.
        for known in ({}, {"one": "a reason"}):
            status, output, rows = self.run_main(silent, known=known)
            self.assertEqual(status, 1)
            self.assertIn("1 caught in both modes", output)
            self.assertEqual([row[2] for row in rows if row[0] == "1"], ["no answer", "no answer"])

    def test_a_pair_needs_both(self):
        pair = [("one", "two", "region_a")]
        known = {"one": "hides", "two": "hides"}
        together = {("region_a", (1, 2), 0): True, ("region_a", (1, 2), 1): True}
        status, output, rows = self.run_main(together, pair, known)
        self.assertEqual(status, 0)
        self.assertIn("1 caught in both modes, 2 only as a part of a pair", output)
        self.assertIn(["1+2", "1", "caught", "region_a", "one + two"], rows)
        self.assertIn(["2", "1", "alone: not caught", "region_a", "two"], rows)
        for extra, verdict in (({("region_a", (1,), 0): True}, "one alone is enough"),
                               ({("region_a", (2,), 0): True}, "one alone is enough"),
                               ({("region_a", (2,), 0): None}, "no answer"),
                               ({("region_a", (1, 2), 0): None}, "no answer"),
                               ({("region_a", (1, 2), 0): False}, "not caught")):
            with self.subTest(extra=extra):
                status, output, rows = self.run_main({**together, **extra}, pair, known)
                self.assertEqual(status, 1)
                self.assertIn("0 caught in both modes", output)
                self.assertIn(["1+2", "0", verdict, "region_a", "one + two"], rows)

    def test_a_reason_excuses_only_what_no_case_notices(self):
        status, output, _ = self.run_main(self.CAUGHT_TWO, known={"one": "a reason"})
        self.assertEqual(status, 0)
        self.assertIn(schemes.NOTHING_YET + "a reason", output)
        self.assertEqual(self.run_main(self.CAUGHT_TWO, known={"one": "a reason"}, options=["--strict"])[0], 1)
        self.assertEqual(self.run_main({("region_a", (1,), 1): True, **self.CAUGHT_TWO}, known={"one": "a reason"})[0], 1)

    def test_earlier_results_only_change_the_order(self):
        with tempfile.TemporaryDirectory() as directory:
            file = Path(directory) / "last.tsv"
            file.write_text("# a note\n9\t0\tcaught\tregion_b\tone\n9\t1\tno answer\tregion_a\tone\n"
                            "9\t1\ttry first\tregion_gone\tone\n")
            first = schemes.earlier([file])
            self.assertEqual(first, {"one": ["region_b", "region_gone"]})
            file.write_text("no results\n")
            with self.assertRaisesRegex(SystemExit, "no file of results"):
                schemes.earlier([file])
        cases = ["region_a", "region_b"]
        table = {("region_b", (1,), 0): True, ("region_b", (1,), 1): True}
        with self.answers(table) as asked:
            self.assertEqual(schemes.ask_break("unit", cases, 1, first["one"]), [("caught", "region_b")] * 2)
            self.assertEqual(asked.call_count, 2)
        # What they name no longer fails, so every other case is asked.
        with self.answers({("region_a", (1,), 0): True, ("region_a", (1,), 1): True}):
            self.assertEqual(schemes.ask_break("unit", cases, 1, first["one"]), [("caught", "region_a")] * 2)
        with self.answers({}) as asked:
            self.assertEqual(schemes.ask_break("unit", cases, 1, first["one"]), [("not caught", "")] * 2)
            self.assertEqual(asked.call_count, 4)

    def test_a_program_is_found_in_the_part_that_has_it_now(self):
        name = sorted(file.stem for file in (schemes.ROOT / "tests/region_programs/refuse").glob("*.gti"))[-1]
        case = schemes.case_of(f"refuse/{name}")
        self.assertIn(case, checker.CASE.findall((schemes.ROOT / "tests/unit/region_programs.cpp").read_text()))
        result = subprocess.CompletedProcess([], 1, f"FAIL {case}\n".encode(), f"refuse {name}\n".encode())
        with mock.patch.object(subprocess, "run", return_value=result):
            self.assertEqual(schemes.ask("unit", [case], 1, 0), (schemes.CAUGHT, f"refuse/{name}"))
        self.assertIsNone(schemes.case_of("refuse/no_such_program"))
        self.assertEqual(schemes.case_of("region_case"), "region_case")
        with tempfile.TemporaryDirectory() as directory:
            file = Path(directory) / "last.tsv"
            file.write_text(f"9\t0\tcaught\trefuse/{name}\tone\n9\t1\tcaught\trefuse/no_such_program\tone\n")
            self.assertEqual(schemes.earlier([file]), {"one": [case]})

    def test_a_tree_that_changes_proves_nothing(self):
        for answer in (True, None):
            for mode in (0, 1):
                with self.subTest(answer=answer, mode=mode), self.assertRaisesRegex(SystemExit, "region_a"):
                    self.run_main({("region_a", (), mode): answer, **self.CAUGHT_TWO})
        # It changes after the first round.
        with mock.patch.object(schemes, "quickest_first", side_effect=[["region_a", "region_b"], SystemExit("changed")]), \
                self.assertRaisesRegex(SystemExit, "changed"):
            self.run_main(self.CAUGHT_TWO)

    def test_pairs_name_real_breaks_and_cases(self):
        names = {name for name, *_ in checker.breaks}
        with mock.patch.object(schemes, "CASE", checker.CASE), mock.patch.object(schemes, "OTHER", (schemes.CASE, "")), \
                mock.patch.object(schemes, "FILES", ["region_*.cpp"]):
            cases = set(schemes.unit_cases())
        self.assertTrue(checker.pairs)
        for one, other, case in checker.pairs:
            self.assertLessEqual({one, other}, names)
            self.assertIn(case, cases)

    def test_a_break_without_a_test_is_not_an_undetected_one(self):
        result = subprocess.CompletedProcess([], 0, b"PASS region_case\n", b"note\ngti-region-break 1\n")
        missed, caught = [(schemes.MISSED, "")] * 2, [(schemes.CAUGHT, "region_case")] * 2
        with mock.patch.object(schemes, "reached", set()), mock.patch.object(subprocess, "run", return_value=result):
            self.assertRegex(schemes.result_of(1, missed), "NO TEST RUNS IT")
            schemes.quickest_first("unit", ["region_case"], 1)
            self.assertRegex(schemes.result_of(1, missed), "^NOT CAUGHT")
            self.assertRegex(schemes.result_of(2, missed), "NO TEST RUNS IT")
            self.assertEqual(schemes.result_of(2, caught), "region_case")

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
