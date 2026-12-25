#!/usr/bin/env python3

"""Self-tests of `borrow_gate.py`: does it fail when it should? Runs without a compiler."""

from __future__ import annotations

import argparse
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_gate as gate
from debug.borrow_gate import (ACCEPTED, CRASH, ELSEWHERE, FALSE, INVALID, NOT_JUDGED, RIGHT, SHARED, UNSUPPORTED,
                               Found)


def report(*bodies: tuple[str, str, int], word: str = "region-check") -> str:
    """The output of the check: (function, verdict, line of a rejection)."""
    count = {verdict: sum(v == verdict for _, v, _ in bodies) for verdict in ("accepted", "rejected", "unsupported")}
    numbers = f"accepted={count['accepted']} rejected={count['rejected']} unsupported={count['unsupported']}"
    lines = [f"{word} summary: mir=yes checked={len(bodies)} {numbers} errors=0 time-us=1"]
    lines += [f"{word} reject: kind=relation-missing function={name} line={line} column=1 file=/x.gti"
              for name, verdict, line in bodies if verdict == "rejected"]
    lines += [f"{word} body {name} [3 {n}]: {verdict} instructions=1 points=1" for n, (name, verdict, _) in enumerate(bodies)]
    lines += [f"{word} unsupported: closures: {count['unsupported']} bodies"] * bool(count["unsupported"])
    return "\n".join([*lines, f"{word} total: program={len(bodies)} bodies={len(bodies)} {numbers} skipped-empty=0 "
                      "skipped-startup=0 skipped-omitted=0 unaccounted=0 verify-us=1"]) + "\n"


GOOD, BAD = report(("main", "accepted", 0)), report(("main", "accepted", 0), ("f", "rejected", 7))
BORROW, OTHER = "x.gti:1:1: error[GTI-S2017]: borrowed\n", "x.gti:1:1: error[GTI-P0001]: Expect expression.\n"


class Judge(unittest.TestCase):
    def test_program_that_compiles_today_is_judged_behind_its_stop(self):
        def said(kind, refusal="", beside=""):
            return gate.still_valid({"new": {"kind": kind, "behind_refusal": refusal, "beside_error": beside}})
        self.assertEqual(said("accept"), RIGHT)
        self.assertEqual(said("reject"), FALSE)
        self.assertEqual(said("unsupported"), UNSUPPORTED)
        self.assertEqual(said("not reached", refusal="accept"), RIGHT)
        self.assertEqual(said("not reached", refusal="reject"), FALSE)
        self.assertEqual(said("ice", beside="unsupported"), UNSUPPORTED)
        for unknown in (said("not reached"), said("ice", beside="no MIR"), said("ice", refusal="accept")):
            self.assertEqual(unknown, NOT_JUDGED)

    def test_reads_the_verdict(self) -> None:
        for status, output, kind in (
                (0, GOOD, "accept"), (0, BAD, "reject"), (1, BAD + BORROW, "reject"),
                (0, report(("main", "unsupported", 0)), "unsupported"),
                (0, "", NOT_JUDGED), (0, GOOD.replace("accepted=1", "accepted=2", 1), NOT_JUDGED),
                (0, GOOD.replace("unaccounted=0", "unaccounted=1"), NOT_JUDGED),
                (1, GOOD + "error[GTI-B0001]: Internal compiler error\n", NOT_JUDGED),
                (1, "region-check NOT JUDGED: refused today: borrowed\n" + BORROW, NOT_JUDGED),
                (1, "region-check NOT JUDGED: refused today: Expect expression.\n" + OTHER, INVALID),
                (-1, "stopped after 20 s", NOT_JUDGED), (-11, "", CRASH), (139, "", CRASH)):
            with self.subTest(status=status, output=output[:80]):
                self.assertEqual(gate.judge(status, output).kind, kind)

    def test_the_report_past_refusals_counts(self) -> None:
        hidden = "region-check NOT JUDGED: refused today: borrowed\n" + BORROW
        found = gate.judge(1, hidden + report(("f", "rejected", 7), word="past-refusal"))
        self.assertEqual((found.kind, found.places), ("reject", [("f", 7)]))
        self.assertEqual(gate.judge(1, hidden + report(("f", "accepted", 0), word="past-refusal")).kind, "accept")

    def test_without_a_proof_the_default_checker_must_refuse(self) -> None:
        for kind in (UNSUPPORTED, NOT_JUDGED, "reject", INVALID):
            with self.subTest(kind=kind):
                self.assertIn("it compiles although", gate.as_default(Found(kind), 0, ""))
                self.assertEqual(gate.as_default(Found(kind), 1, BORROW), "")
                self.assertIn("without an error", gate.as_default(Found(kind), 1, "sorry\n"))
                self.assertIn("stops with", gate.as_default(Found(kind), 139, BORROW))
        self.assertEqual(gate.as_default(Found("accept"), 0, ""), "")
        self.assertIn("refused", gate.as_default(Found("accept"), 1, BORROW))

    def test_reads_the_reasons_from_the_source(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / "body.cpp").write_text(
                '// "a comment without a reason"\n'
                'unsupported("a drop without its place"); name = "a borrow";\n'
                'return "a virtual method that relates the "\n    "lifetimes of its type arguments";\n'
                'reason = "a member of " + name + ", whose lifetimes are not kept";\n', encoding="utf-8")
            self.assertEqual(gate.source_reasons(Path(folder)), {
                "a drop without its place": "body.cpp",
                "a virtual method that relates the lifetimes of its type arguments": "body.cpp"})

    def test_a_rejection_counts_at_its_place(self) -> None:
        at = lambda *places: Found("reject", list(places))
        for expected, found, said in (
                ({"expect": "reject", "in": ["f"]}, at(("f", 7)), RIGHT),
                ({"expect": "reject", "in": ["f"]}, at(("g", 7)), ELSEWHERE),
                ({"expect": "reject", "lines": [7]}, at(("g", 7)), RIGHT),
                ({"expect": "reject", "in": ["f"], "lines": [7]}, at(("f", 8), ("g", 7)), ELSEWHERE),
                ({"expect": "reject", "in": ["f", "g"], "every": True}, at(("f", 7)), ACCEPTED),
                ({"expect": "reject", "in": ["f", "g"], "every": True}, at(("f", 7), ("g", 9)), RIGHT),
                ({"expect": "reject"}, at(("help", 7)), SHARED),
                ({"expect": "reject"}, at(("help", 7), ("f", 1)), RIGHT),
                ({"expect": "reject"}, Found("accept"), ACCEPTED), ({"expect": "accept"}, Found("accept"), RIGHT),
                ({"expect": "accept"}, at(("f", 7)), FALSE), ({"expect": "reject"}, Found("unsupported"), UNSUPPORTED),
                ({"expect": "reject", "in": ["f"]}, Found("unsupported", accepted=("f",)), ACCEPTED),
                ({"expect": "reject", "in": ["f", "g"]}, Found("unsupported", accepted=("f",)), UNSUPPORTED),
                ({"expect": "reject", "in": ["f", "g"], "every": True}, Found("unsupported", accepted=("f",)), ACCEPTED),
                ({"expect": "accept", "in": ["f"]}, Found("unsupported", accepted=("f",)), UNSUPPORTED),
                ({"expect": "accept"}, Found(CRASH), CRASH)):
            with self.subTest(expected=expected, found=found):
                self.assertEqual(gate.outcome(expected, ["help"], found), said)

    def test_only_a_known_outcome_passes(self) -> None:
        self.assertEqual(gate.worse("s", {"p": UNSUPPORTED}, {"p": UNSUPPORTED}), [])
        self.assertEqual(gate.worse("s", {"p": UNSUPPORTED}, {"p": NOT_JUDGED}), [])
        self.assertEqual(len(gate.worse("s", {"p": UNSUPPORTED}, {})), 1)
        self.assertEqual(len(gate.worse("s", {"p": FALSE}, {"p": UNSUPPORTED})), 1)
        for never in (ACCEPTED, CRASH, INVALID):
            self.assertEqual(len(gate.worse("s", {"p": never}, {"p": never})), 1)

    def test_a_pair(self) -> None:
        def result(rust: str, new: str, relation: bool = False, codes: tuple[str, ...] = ()) -> dict:
            return {"rust": {"kind": rust, "relation": relation}, "new": {"kind": new, "codes": list(codes)},
                    "elsewhere": False, "accepted_wrong": []}
        for given, blamed, said in (
                (result("reject", "accept"), False, ACCEPTED), (result("accept", "accept"), False, RIGHT),
                (result("reject", "accepted, bodies not confirmed"), False, ACCEPTED),
                (result("accept", "reject"), False, FALSE), (result("reject", "ice"), False, NOT_JUDGED),
                (result("reject", "crash"), False, CRASH), (result("reject", "unsupported"), False, UNSUPPORTED),
                (result("reject", "reject", True, ("relation-missing",)), False, RIGHT),
                (result("reject", "reject", True, ("lifetime-too-short",)), False, ELSEWHERE),
                (result("reject", "reject", False, ("relation-missing",)), False, ELSEWHERE),
                (result("reject", "reject", False, ("relation-missing", "written-while-borrowed")), False, RIGHT),
                (result("reject", "reject", True, ("lifetime-too-short",)), True, RIGHT),
                (result("reject", "reject", False, ("written-while-borrowed",)) | {"elsewhere": True}, False, ELSEWHERE),
                (result("reject", "reject", True, ("lifetime-too-short",)) | {"elsewhere": True}, True, ELSEWHERE),
                (result("reject", "unsupported") | {"accepted_wrong": ["f"]}, False, ACCEPTED)):
            with self.subTest(given=given, blamed=blamed):
                self.assertEqual(gate.pair_outcome(given, blamed), said)


class Run(unittest.TestCase):
    def gate(self, root: Path, files: list[str], listed: dict, known: dict, answers: dict[str, tuple[int, str]],
             *more: str) -> tuple[int, str]:
        data = root / "gate"
        (data / "s").mkdir(parents=True)
        for name in files:
            (data / "s" / f"{name}.gti").write_text("int main() { return 0; }\n")
        (data / "sets.json").write_text(json.dumps([{"set": "s", "mode": "all", "about": "", "programs": listed}]))
        (data / "pairs.json").write_text("[]")
        (data / "known.json").write_text(json.dumps(known))
        (root / "gti").write_text("")
        out = io.StringIO()
        with mock.patch.object(gate, "ROOT", root), mock.patch.object(gate, "DATA", data), \
                mock.patch.object(gate, "KNOWN", data / "known.json"), mock.patch.object(gate, "opened", return_value=[]), \
                mock.patch.object(gate, "invoke", side_effect=lambda command, cwd, seconds=0: next(
                    answers[Path(word).stem] for word in command if word.endswith(".gti"))), \
                contextlib.redirect_stdout(out):
            status = gate.main(["--compiler", str(root / "gti"), "--only", "s", *more])
        return status, out.getvalue()

    def test_passes_and_fails(self) -> None:
        listed = {"bad": {"expect": "reject", "in": ["f"]}, "good": {"expect": "accept"}}
        right = {"bad": (1, BAD), "good": (0, GOOD)}
        later = {"good": (0, report(("main", "unsupported", 0)))}
        for title, files, known, answers, status in (
                ("all right", ["bad", "good"], {}, right, 0),
                ("accepted", ["bad", "good"], {}, {**right, "bad": (0, GOOD)}, 1),
                ("accepted and listed", ["bad", "good"], {"s": {"bad": ACCEPTED}}, {**right, "bad": (0, GOOD)}, 1),
                ("not listed gap", ["bad", "good"], {}, {**right, **later}, 1),
                ("known gap", ["bad", "good"], {"s": {"good": UNSUPPORTED}}, {**right, **later}, 0),
                ("a file is missing", ["good"], {}, right, 1),
                ("a file is not listed", ["bad", "good", "other"], {}, right, 1),
                ("a known one did not run", ["bad", "good"], {"s": {"gone": UNSUPPORTED}}, right, 1)):
            with self.subTest(title), tempfile.TemporaryDirectory() as folder:
                self.assertEqual(self.gate(Path(folder), files, listed, known, answers)[0], status)

    def test_records_gaps_and_no_hole(self) -> None:
        listed = {"bad": {"expect": "reject"}, "good": {"expect": "accept"}}
        gap = {"bad": (1, BAD), "good": (0, report(("main", "unsupported", 0)))}
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.gate(Path(folder), ["bad", "good"], listed, {}, gap, "--record")[0], 0)
            self.assertEqual(json.loads((Path(folder) / "gate/known.json").read_text()), {"s": {"good": UNSUPPORTED}})
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.gate(Path(folder), ["bad", "good"], listed, {}, {**gap, "bad": (0, GOOD)}, "--record")[0], 1)
            self.assertEqual(json.loads((Path(folder) / "gate/known.json").read_text()), {})

    def test_nothing_selected_fails(self) -> None:
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(gate, "opened", return_value=[]), \
                contextlib.redirect_stdout(io.StringIO()):
            compiler = Path(folder) / "gti"
            compiler.write_text("")
            self.assertEqual(gate.Gate(argparse.Namespace(compiler=compiler, only=["nothing"], rust_verdicts=None, jobs=1,
                                                          output=None, record=False, default_setting=None)).run(), 1)


class Data(unittest.TestCase):
    def test_every_program_has_an_expectation_and_a_file(self) -> None:
        sets = json.loads((gate.DATA / "sets.json").read_text(encoding="utf-8"))
        for one in sets:
            for name, entry in one["programs"].items():
                with self.subTest(set=one["set"], program=name):
                    self.assertIn(entry["expect"], ("accept", "reject"))
                    self.assertFalse(entry["expect"] == "accept" and (entry.get("in") or entry.get("lines")))
                    files = [gate.ROOT / entry["file"]] if "file" in entry else \
                        [gate.DATA / one["set"] / f"{name}.gti", gate.DATA / one["set"] / name / "main.gti"]
                    self.assertEqual(sum(file.exists() for file in files), 1)
                    if entry["expect"] == "reject" and not entry.get("in") and not entry.get("lines"):
                        self.assertTrue(one.get("shared"), "the place of the error")

    def test_each_reason_without_a_verdict_has_programs(self) -> None:
        listed = json.loads(gate.UNPROVEN.read_text(encoding="utf-8"))
        known = {case.key for case in gate.cases()}
        self.assertTrue(listed["before_the_switch"])
        for one in listed["reasons"]:
            with self.subTest(reason=one["reason"]):
                self.assertIn(one["kind"], (UNSUPPORTED, NOT_JUDGED))
                pairs, files = one.get("pairs", []), one.get("programs", [])
                self.assertTrue(pairs or files)
                self.assertLessEqual(set(pairs), known)
                self.assertTrue(all((gate.ROOT / file).is_file() for file in files))

    def test_a_reason_without_a_program_is_explained_once(self) -> None:
        listed = json.loads(gate.UNPROVEN.read_text(encoding="utf-8"))
        texts = [text for group in listed["no_program"] for text in group["reasons"]]
        self.assertEqual(len(texts), len(set(texts)))
        self.assertTrue(all(group["why"] and group["reasons"] for group in listed["no_program"]))
        # One that a program reaches belongs to the others, which the switch has to turn into errors.
        self.assertFalse([text for text in texts for one in listed["reasons"] if text in one["reason"]])

    def test_no_name_of_a_machine(self) -> None:
        for file in [Path(gate.__file__), *gate.DATA.rglob("*")]:
            if file.is_file():
                self.assertNotRegex(file.read_text(encoding="utf-8"), r"/Users/|/home/|/private/")


if __name__ == "__main__":
    unittest.main()
