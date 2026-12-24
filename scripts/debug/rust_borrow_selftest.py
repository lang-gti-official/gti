#!/usr/bin/env python3
"""Check that the Rust borrow comparison detects what it claims to detect.

The comparison itself needs rustc and is run by hand. These checks drive its
decisions with recorded messages and stand-in compilers, so they need neither
rustc nor a GTI build. `selftest.py` runs them.
"""

from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import rust_borrow_comparison as comparison
from debug import rust_borrow_model as model


class ModelTest(unittest.TestCase):
    def test_every_case_renders_and_round_trips(self) -> None:
        keys = set()
        for case in model.cases():
            self.assertEqual(model.parse_key(case.key), case)
            keys.add(case.key)
            for text in model.render(case):
                self.assertEqual(text.count("{"), text.count("}"), case.key)
                self.assertNotIn("{}", text.replace("out{}", "").replace("sink{}", "")
                                 .replace("part{}", "").replace("items{}", "")
                                 .replace(" {}", "").replace("Box o{}", "").replace("Box p{}", "")
                                 .replace("int> o{}", "").replace("int> p{}", ""), case.key)
        self.assertGreater(len(keys), 5000)

    def test_every_axis_value_is_used(self) -> None:
        used = [set(column) for column in zip(*(c.key.split("/") for c in model.cases()))]
        self.assertEqual(used, [set(model.OWNERS), set(model.HOLDERS), set(model.ROUTES),
                                set(model.CONTROLS), set(model.EVENTS), set(model.USES)])

    def test_unknown_and_inadmissible_keys_are_refused(self) -> None:
        for key in ("int/class/push/once/none", "int/class/push/once/none/other",
                    "int/class/push/once/move/value", "int/enum/assign/once/none/value"):
            with self.assertRaises((ValueError, TypeError)):
                model.parse_key(key)

    def test_the_event_changes_both_programs(self) -> None:
        quiet = model.render(model.parse_key("string/class/push/once/none/value"))
        write = model.render(model.parse_key("string/class/push/once/write/value"))
        self.assertNotEqual(quiet.gti, write.gti)
        self.assertNotEqual(quiet.rust, write.rust)


class VerdictTest(unittest.TestCase):
    def gti(self, status: int, *errors: str) -> str:
        return comparison.classify_gti(
            status, "\n".join(f"t.gti:1:1: error[{e}]: text" for e in errors)).kind

    def rust(self, status: int, *errors: str) -> str:
        return comparison.classify_rust(status, "\n".join(errors)).kind

    def test_gti(self) -> None:
        self.assertEqual(self.gti(0), "accept")
        self.assertEqual(self.gti(65, "GTI-S2017"), "reject")
        self.assertEqual(self.gti(65, "GTI-S2045", "GTI-S2127"), "reject")
        # A second, unrelated error means borrowing did not decide the result.
        self.assertEqual(self.gti(65, "GTI-S2017", "GTI-S2003"), "other")
        self.assertEqual(self.gti(65, "GTI-S2017", "GTI-B0001"), "ice")
        # A crash without a diagnostic is not a rejection.
        self.assertEqual(self.gti(-11), "ice")

    def test_rust(self) -> None:
        self.assertEqual(self.rust(0), "accept")
        self.assertEqual(self.rust(1, "error[E0597]: `x` does not live long enough",
                                   "error: aborting due to 1 previous error"), "reject")
        self.assertEqual(self.rust(1, "error: lifetime may not live long enough"), "reject")
        self.assertEqual(self.rust(1, "error[E0308]: mismatched types"), "other")
        self.assertEqual(self.rust(1, "error[E0597]: `x`", "error[E0308]: mismatched"), "other")
        self.assertEqual(self.rust(1), "other")

    def test_outcomes(self) -> None:
        verdict = comparison.Verdict
        expected = {
            ("accept", "accept"): "agree", ("reject", "reject"): "agree",
            ("accept", "reject"): "UNSOUND?", ("reject", "accept"): "too strict",
            ("ice", "accept"): "ICE", ("ice", "reject"): "ICE",
            ("other", "accept"): "invalid", ("accept", "other"): "invalid",
            ("ice", "other"): "invalid"}
        for (gti, rust), outcome in expected.items():
            self.assertEqual(comparison.outcome(verdict(gti), verdict(rust)), outcome)


class LimitTest(unittest.TestCase):
    """A process that passes a limit has crashed. It never gives a verdict."""

    def outcome(self, program: str) -> tuple[int, str]:
        return comparison.invoke([sys.executable, "-c", program], Path("/"))

    def limit(self, name: str, value: int) -> None:
        original = getattr(comparison, name)
        self.addCleanup(setattr, comparison, name, original)
        setattr(comparison, name, value)

    def test_within_the_limits(self) -> None:
        self.assertEqual(self.outcome("import sys; print('x' * 9); sys.exit(3)"),
                         (3, "x" * 9 + "\n"))

    def test_memory(self) -> None:
        self.limit("MEMORY_BYTES", 200 << 20)
        status, output = self.outcome(
            "import time; print('error[GTI-S2017]: no', flush=True); x = bytearray(400 << 20)\n"
            "for i in range(0, len(x), 4096): x[i] = 1\ntime.sleep(60)")
        self.assertEqual((status, output), (-1, "stopped above 200 MB"))
        self.assertEqual(comparison.classify_gti(status, output).kind, comparison.ICE)
        self.assertEqual(comparison.classify_rust(status, output).kind, comparison.OTHER)

    def test_time(self) -> None:
        self.limit("TIMEOUT_SECONDS", 1)
        status, output = self.outcome("import time; time.sleep(60)")
        self.assertEqual((status, output), (-1, "stopped after 1 s"))

    def test_a_crash_after_a_diagnostic_is_no_rejection(self) -> None:
        output = "error[GTI-S2017]: no\n"
        self.assertEqual(comparison.classify_gti(1, output).kind, comparison.REJECT)
        self.assertEqual(comparison.classify_gti(-6, output).kind, comparison.ICE)
        self.assertEqual(comparison.classify_rust(-6, "error[E0597]: no").kind, comparison.OTHER)


class RunTest(unittest.TestCase):
    """Whole runs with stand-in compilers over a few cases."""

    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.accept = self.script("accept", "exit 0")
        self.reject = self.script(
            "reject", "echo 't.gti:1:1: error[GTI-S2017]: x' >&2; exit 65")
        self.rust_reject = self.script("rust_reject", "echo 'error[E0597]: x' >&2; exit 1")
        # Builds a program that exits with 3, as an unsound one may.
        self.builds = self.script(
            "builds", 'out=""; while [ $# -gt 0 ]; do [ "$1" = -o ] && out="$2"; shift; done\n'
                      '[ "$out" = /dev/null ] && exit 0\n'
                      "printf '#!/bin/sh\\nexit 3\\n' > \"$out\"; chmod +x \"$out\"")

    def script(self, name: str, body: str) -> str:
        path = self.root / name
        path.write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8")
        path.chmod(0o755)
        return str(path)

    def compare(self, compiler: str, rustc: str) -> comparison.Result:
        return comparison.compare(model.parse_key("int/class/push/once/none/value"),
                                  compiler, rustc, self.root)

    def test_unsound_program_is_run(self) -> None:
        result = self.compare(self.builds, self.rust_reject)
        self.assertEqual(result.outcome, "UNSOUND?")
        self.assertEqual(result.runs, {"-O0": 3, "-O3": 3})
        self.assertTrue(result.misbehaves)

    def test_agreement_and_strictness(self) -> None:
        self.assertEqual(self.compare(self.accept, self.accept).outcome, "agree")
        self.assertEqual(self.compare(self.reject, self.rust_reject).outcome, "agree")
        self.assertEqual(self.compare(self.reject, self.accept).outcome, "too strict")

    def test_check_needs_an_explanation_and_reports_stale_entries(self) -> None:
        reviewed = self.root / "reviewed.json"
        original = comparison.REVIEWED
        self.addCleanup(setattr, comparison, "REVIEWED", original)
        comparison.REVIEWED = reviewed

        def check(entries: list[dict], only: list[str], kind: str = "all",
                  compiler: str | None = None, rustc: str | None = None) -> int:
            reviewed.write_text(json.dumps(entries), encoding="utf-8")
            arguments = comparison.argparse.Namespace(
                rustc=rustc or self.accept, compiler=compiler or self.reject, only=only,
                jobs=4, keep=None, json=None, all=False, check=kind)
            with open("/dev/null", "w", encoding="utf-8") as sink:
                stdout, sys.stdout = sys.stdout, sink
                try:
                    return comparison.run(arguments)
                finally:
                    sys.stdout = stdout

        case = ["int/class/push/once/none/value"]
        strict = {"match": "int/*", "outcome": "too strict", "reason": "why"}
        self.assertEqual(check([], case), 1)
        self.assertEqual(check([strict], case), 0)
        self.assertEqual(check([{**strict, "outcome": "ICE"}], case), 1)
        with self.assertRaises(ValueError):
            check([{**strict, "reason": " "}], case)
        # `unsound` ignores a false rejection but never an accepted unsound program.
        self.assertEqual(check([], case, "unsound"), 0)
        self.assertEqual(check([], case, "unsound", self.builds, self.rust_reject), 1)
        unsound = {**strict, "outcome": "UNSOUND?"}
        self.assertEqual(check([unsound], case, "unsound", self.builds, self.rust_reject), 0)

    def test_a_full_run_reports_an_entry_that_explains_nothing(self) -> None:
        original = comparison.REVIEWED, comparison.cases
        self.addCleanup(lambda: (setattr(comparison, "REVIEWED", original[0]),
                                 setattr(comparison, "cases", original[1])))
        comparison.REVIEWED = self.root / "reviewed.json"
        comparison.REVIEWED.write_text(json.dumps(
            [{"match": "*", "outcome": "UNSOUND?", "reason": "fixed since"}]), encoding="utf-8")
        comparison.cases = lambda: [model.parse_key("int/class/push/once/none/value")]
        arguments = comparison.argparse.Namespace(
            rustc=self.accept, compiler=self.accept, only=["*"], jobs=1, keep=None, json=None,
            all=False, check="unsound")
        with open("/dev/null", "w", encoding="utf-8") as sink:
            stdout, sys.stdout = sys.stdout, sink
            try:
                self.assertEqual(comparison.run(arguments), 1)
            finally:
                sys.stdout = stdout

    def test_reviewed_file_is_valid(self) -> None:
        keys = [case.key for case in model.cases()]
        for entry in comparison.load_reviewed(comparison.REVIEWED):
            self.assertTrue(any(comparison.fnmatchcase(key, entry.match) for key in keys),
                            f"{entry.match} matches no case")


if __name__ == "__main__":
    unittest.main()
