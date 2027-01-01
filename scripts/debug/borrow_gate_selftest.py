#!/usr/bin/env python3

"""Self-tests of `borrow_gate.py`: does it fail when it should? Runs without a compiler."""

from __future__ import annotations

import argparse
import contextlib
from fnmatch import fnmatchcase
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
from debug import borrow_gate as gate, borrow_library_bodies, borrow_old_errors
from debug.borrow_gate import (ACCEPTED, CRASH, ELSEWHERE, FALSE, INVALID, NOT_JUDGED, RIGHT, SHARED, UNSUPPORTED,
                               Found)


def report(*bodies: tuple[str, str, int], word: str = "region-check") -> str:
    """The output of the check: (function, verdict, line of a rejection)."""
    count = {verdict: sum(v == verdict for _, v, _ in bodies) for verdict in ("accepted", "rejected", "unsupported")}
    numbers = f"accepted={count['accepted']} rejected={count['rejected']} unsupported={count['unsupported']}"
    lines = [f"{word} summary: mir=yes checked={len(bodies)} {numbers} errors=0 time-us=1"]
    lines += [f"{word} reject: kind=relation-missing function={name} line={line} column=1 file=/x.gti\nregion-check origin: borrow-file=-"
              for name, verdict, line in bodies if verdict == "rejected"]
    lines += [f"{word} body {name} [3 {n}]: {verdict} instructions=1 points=1" for n, (name, verdict, _) in enumerate(bodies)]
    lines += [f"{word} unsupported: closures: {count['unsupported']} bodies"] * bool(count["unsupported"])
    return "\n".join([*lines, f"{word} total: program={len(bodies)} bodies={len(bodies)} {numbers} skipped-empty=0 "
                      "skipped-startup=0 skipped-omitted=0 unaccounted=0 verify-us=1"]) + "\n"


def mir(*work: str, empty: tuple[str, ...] = ()) -> str:
    """What `--emit-mir` writes, for bodies with these addresses."""
    def body(address: str, code: str) -> str:
        kind, owner = address.split()
        return (f"function @{owner} declaration=1 definition=source may-raise-defined-failure=0\n"
                f"body kind={kind} owner={owner} entry=bb1\n{code}")
    return "mir-v1\n" + "".join([*(body(one, "  i1 load\n") for one in work), *(body(one, "  term return\n") for one in empty)])


GOOD, BAD = report(("main", "accepted", 0)), report(("main", "accepted", 0), ("f", "rejected", 7))
BORROW, OTHER = "x.gti:1:1: error[GTI-S2017]: borrowed\n", "x.gti:1:1: error[GTI-P0001]: Expect expression.\n"


class RulesThatStay(unittest.TestCase):
    def test_only_its_own_error_and_a_valid_twin_are_right(self):
        fails = gate.rule_fails
        self.assertEqual(fails("GTI-S2061", (1, {"GTI-S2061"}), (0, set())), [])
        self.assertIn("is gone", fails("GTI-S2061", (0, set()), (0, set()))[0])
        self.assertIn("not by GTI-S2061 alone", fails("GTI-S2061", (1, {"GTI-S2061", "GTI-S2068"}), (0, set()))[0])
        self.assertEqual(fails("GTI-S2061", (1, {"GTI-S2061", "GTI-S2057"}), (0, set()), beside="GTI-S2057"), [])
        self.assertIn("stopped by GTI-S2057", fails("GTI-S2061", (1, {"GTI-S2057"}), (0, set()), beside="GTI-S2057")[0])
        self.assertIn("no error", fails("GTI-S2061", (139, set()), (0, set()))[0])
        self.assertIn("twin", fails("GTI-S2061", (1, {"GTI-S2061"}), (1, {"GTI-S2061"}))[0])
        self.assertEqual(fails("GTI-S2045", (1, {"GTI-S2045"}), (1, {"GTI-S2045"}), True), [])
        self.assertIn("compiles", fails("GTI-S2045", (1, {"GTI-S2045"}), (0, set()), True)[0])

    def test_a_wrong_program_is_accepted_only_by_the_second_summary(self):
        refused = "region-check NOT JUDGED: refused today: x\n"
        summary = "past-refusal summary: mir=yes checked=3 accepted=%d rejected=%d unsupported=0 errors=0 time-us=5\n"
        self.assertTrue(gate.accepts_past_refusals(refused + summary % (3, 0)))
        self.assertFalse(gate.accepts_past_refusals(refused + summary % (2, 1)))
        self.assertFalse(gate.accepts_past_refusals(refused))

    def test_no_rule_that_stays_is_one_that_the_checker_replaces(self):
        listed = json.loads((gate.DATA / "rules_that_stay.json").read_text(encoding="utf-8"))
        replaced = gate.replaced_errors(gate.ROOT / "src/compiler/regions/check.cpp")
        self.assertIn("GTI-S2017", replaced)
        self.assertFalse(replaced & {one["code"] for one in listed["stay"]})
        self.assertLessEqual({one["code"] for one in listed["split"] + listed["until"] if "valid_twin" not in one}, replaced)

    def test_each_pair_that_a_message_names_exists(self):
        messages = json.loads((gate.DATA / "old_errors.json").read_text(encoding="utf-8"))["messages"]
        named = {one["pair"] for site in messages for one in site.get("messages") or [site] if "pair" in one}
        listed = json.loads((gate.DATA / "rules_that_stay.json").read_text(encoding="utf-8"))
        self.assertLessEqual(named, {one["program"] for group in ("stay", "split", "until", "lost") for one in listed[group]})


class Library(unittest.TestCase):
    def test_tells_plain_from_generic_functions(self):
        found = borrow_library_bodies.scan(
            "namespace std {\n// int not_this() { }\nexport int one() { return 1; }\nint two<T>(T x) { return 2; }\n"
            "class Box<T> {\n  T& get() { return this.at; }\n  bool operator==(Box<T>& o) { return true; }\n  ~Box() { this.end(); }\n  Box() {}\n  int only_declared();\n};\n}\n")
        self.assertEqual(found.unread, [])
        self.assertEqual([(f.key, f.generic, f.exported) for f in found.functions],
                         [("one", False, True), ("two", True, False), ("Box::get", True, False), ("Box::operator", True, False), ("Box::destructor", True, False)])

    def argument_run(self, file, offset, *, borrowed="1", complete="yes", verdict="accepted",
                     fixture="ordinary.gti", qualifier="aa", instance="33", extra=None):
        run = borrow_library_bodies.Run(fixture, compilation="aa")
        run.report = gate.region_check.Report(True, {"accepted": 0, "rejected": 0, "unsupported": 0})
        run.report.bodies["3 1"] = ("same", verdict)
        run.report.proofs["3 1"] = qualifier
        facts = {"file": str(file).encode().hex(), "offset": str(offset), "instance": instance,
                 "constant": "no", "omitted": "no", "coverage": "judged",
                 "generic-arguments": "1", "lifetime-arguments": borrowed, "arguments-complete": complete}
        if extra:
            facts.update(extra)
        run.report.instances["3 1"] = facts
        return run

    def test_actual_generic_arguments_ignore_fixture_names(self):
        with tempfile.TemporaryDirectory() as folder:
            library = Path(folder)
            source = "export int same<T>(T value) { return 0; }"
            (library / "a.gti").write_text(source)
            for borrowed, fixture, expected in (("1", "plain.gti", 0), ("0", "named_borrowed.gti", 1)):
                run = self.argument_run(library / "a.gti", source.index("same"), borrowed=borrowed, fixture=fixture)
                result = borrow_library_bodies.Result({})
                self.assertEqual(borrow_library_bodies.count_generics(result, library, ["a.gti"], [run]), (1, 1))
                self.assertEqual(result.unborrowed.total(), expected)
                self.assertFalse(result.unused or result.problems)

    def test_argument_evidence_does_not_manufacture_a_judgment(self):
        with tempfile.TemporaryDirectory() as folder:
            library = Path(folder)
            source = "export int same<T>(T value) { return 0; }"
            (library / "a.gti").write_text(source)
            for options in ({"verdict": "unsupported"}, {"qualifier": "bb"}, {"instance": "-"}):
                run = self.argument_run(library / "a.gti", source.index("same"), **options)
                result = borrow_library_bodies.Result({})
                borrow_library_bodies.count_generics(result, library, ["a.gti"], [run])
                self.assertEqual(result.generic_unjudged.total(), 1)
                self.assertEqual(result.unused.total(), 0)
                self.assertTrue(result.problems)

    def test_argument_coverage_requires_the_complete_qualified_proof_inventory(self):
        with tempfile.TemporaryDirectory() as folder:
            library = Path(folder)
            source = "export int same<T>(T value) { return 0; }"
            (library / "a.gti").write_text(source)
            run = self.argument_run(library / "a.gti", source.index("same"))
            run.report.bodies["3 2"] = ("other", "accepted")
            result = borrow_library_bodies.Result({})
            borrow_library_bodies.count_generics(result, library, ["a.gti"], [run])
            self.assertEqual(result.generic_unjudged.total(), 1)
            self.assertFalse(result.unused)
            self.assertTrue(result.problems)

    def test_missing_argument_facts_remain_unknown_even_beside_positive_instance(self):
        with tempfile.TemporaryDirectory() as folder:
            library = Path(folder)
            source = "export int same<T>(T value) { return 0; }"
            (library / "a.gti").write_text(source)
            positive = self.argument_run(library / "a.gti", source.index("same"))
            for missing in (True, False):
                unknown = self.argument_run(library / "a.gti", source.index("same"), complete="no")
                if missing:
                    for key in ("generic-arguments", "lifetime-arguments", "arguments-complete"):
                        unknown.report.instances["3 1"].pop(key)
                result = borrow_library_bodies.Result({})
                borrow_library_bodies.count_generics(result, library, ["a.gti"], [positive, unknown])
                self.assertEqual(result.unknown_arguments.total(), 1)
                self.assertFalse(result.unborrowed or result.unused)
                self.assertTrue(result.problems)

    def test_argument_locations_are_exact_utf8_bytes_and_overload_specific(self):
        with tempfile.TemporaryDirectory() as folder:
            library = Path(folder)
            source = "// ééé\nexport int same<T>(T value) { return 0; }\nexport int same<T>(T value, int n) { return n; }"
            (library / "a.gti").write_text(source)
            offset = len(source[:source.rindex("same")].encode())
            run = self.argument_run(library / "a.gti", offset)
            unrelated = self.argument_run(library.parent / "other" / "a.gti", 20)
            result = borrow_library_bodies.Result({})
            self.assertEqual(borrow_library_bodies.count_generics(result, library, ["a.gti"], [run, unrelated]), (2, 2))
            self.assertEqual(result.unused.total(), 1)
            self.assertFalse(result.unborrowed or result.unknown_arguments)

    def test_generic_argument_metadata_is_fail_closed(self):
        parse = gate.region_check.generic_arguments
        self.assertIsNone(parse({}))
        for facts in ({"generic-arguments": "1"},
                      {"generic-arguments": "1", "lifetime-arguments": "2", "arguments-complete": "yes"},
                      {"generic-arguments": "-1", "lifetime-arguments": "0", "arguments-complete": "yes"},
                      {"generic-arguments": "1", "lifetime-arguments": "0", "arguments-complete": "maybe"}):
            with self.assertRaises(gate.region_check.NotJudged):
                parse(facts)

    def test_what_is_missing_or_no_longer_true_is_a_problem(self):
        listed = {"open": [{"why": "unsupported: x", "functions": ["a", "b"]}], "unjudged": [{"why": "a macro", "functions": {"f: m": 1}}],
                  "unused": [], "unborrowed": [{"why": borrow_library_bodies.NO_REASON, "functions": {"f: n": 1}}]}
        found = borrow_library_bodies.Result({"a": "unsupported: y", "c": "rejected: z"})
        found.unjudged.update({"f: m": 2})
        found.unborrowed.update({"f: n": 1})
        said = "\n".join(borrow_library_bodies.compare(found, listed))
        for part in ("c: rejected: z, and not in the list", "b: listed without a proof, and has one now", "f: m: unjudged, and not in the list",
                     "unborrowed: 1 functions have no reason"):
            self.assertIn(part, said)
        self.assertNotIn("a:", said)

    def test_a_rejection_does_not_pass_as_unsupported(self):
        listed = {"open": [{"why": "unsupported: x", "functions": ["a"]}], "unjudged": [], "unused": [], "unborrowed": []}
        found = borrow_library_bodies.Result({"a": "rejected: x"})
        self.assertEqual(len(borrow_library_bodies.compare(found, listed)), 1)

    def test_every_listed_function_has_a_reason_and_every_test_exists(self):
        listed = json.loads(borrow_library_bodies.LISTED.read_text(encoding="utf-8"))
        for part in ("unjudged", "unused", "unborrowed"):
            self.assertNotIn(borrow_library_bodies.NO_REASON, [group["why"] for group in listed[part]])
        self.assertEqual([test for test in listed["tests"] if not (borrow_library_bodies.ROOT / test).exists()], [])


class OldErrors(unittest.TestCase):
    def reported(self, text):
        with tempfile.TemporaryDirectory() as folder:
            Path(folder, "a.cpp").write_text(text, encoding="utf-8")
            return borrow_old_errors.reported(Path(folder), {"Kept": {"code": "GTI-S2140", "format": "keeps it"}})

    def test_reads_the_function_the_joined_text_and_its_open_parts(self):
        found = self.reported('void Impl::check(int a) {\n  report(at, "Value \'" + name + "\' was; "\n         "moved.", "GTI-S2018");\n}\n')
        self.assertEqual(found, [{"code": "GTI-S2018", "function": "check", "text": "Value '|' was; moved."}])

    def test_reads_an_error_reported_by_name_and_skips_a_comparison(self):
        found = self.reported('void go(int a) {\n  emit(DiagnosticId::Kept);\n  if (one.code == "GTI-S2017") return;\n}\n')
        self.assertEqual(found, [{"code": "GTI-S2140", "function": "go", "text": "keeps it"}])

    def test_inventory_records_emission_coordinates_and_source_hash(self):
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "a.cpp"
            file.write_text('void check() {\n  report("GTI-S2017");\n}\n')
            found = borrow_old_errors.reported(Path(folder), sites=True)
            self.assertEqual((found[0]["file"], found[0]["line"], found[0]["function"]), ("a.cpp", 2, "check"))
            self.assertRegex(found[0]["source_sha256"], "^[0-9a-f]{64}$")

    def test_a_new_and_a_missing_message_are_both_named(self):
        one, two = ({"code": "GTI-S2017", "function": "f", "text": text} for text in ("new", "old"))
        self.assertEqual(borrow_old_errors.differences([one], [one]), [])
        self.assertEqual(len(borrow_old_errors.differences([one], [two])), 2)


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

    def test_a_generic_function_without_a_judgment_needs_an_argument(self) -> None:
        library = borrow_library_bodies
        said = [f"a.gti: f: {library.NO_JUDGMENT}", f"a.gti: f: {library.NO_COVERAGE}"]
        listed = {"open": [], "unjudged": [], "unused": [], "unborrowed": []}
        argued = {**listed, "argued": [{"why": "It takes no value.", "functions": ["a.gti: f"]}]}
        result = library.Result({})
        self.assertEqual(library.compare(result, argued), ["a.gti: f: listed as argued, and it has a judgment"])
        result.problems = said + ["a.gti: g: " + library.NO_JUDGMENT]
        self.assertEqual(library.compare(result, listed), result.problems)
        self.assertEqual(library.compare(result, argued), result.problems[2:])
        self.assertEqual(library.record(result, argued)["argued"], argued["argued"])

    def test_an_error_that_the_valid_twin_gets_too_is_no_verdict(self) -> None:
        def result(name, rust, message="old rule", old="old rule", line=1):
            site = {"code": "GTI-S2045", "line": line, "column": 1, "file": {"source": "entry"}}
            return {"key": f"int/class/s.{name}/once/none/value", "rust": {"kind": rust},
                    "gti": {"kind": "reject", "codes": ["GTI-S2045"], "message": old, "rejection_sites": [site]},
                    "new": {"kind": "reject", "codes": ["GTI-S2045"], "message": message}}
        wrong = result("a_changed_wrong", "reject")
        key = wrong["key"]
        for twin, alike in ((result("a_changed_right", "accept"), True), (result("a_changed_early_right", "accept"), True),
                            (result("a_changed", "accept"), True), (result("b_right", "accept"), False),
                            (result("a_changed_right", "accept", line=2), False),
                            (result("a_changed_right", "accept", message="new rule"), False),
                            (result("a_changed_right", "reject"), False)):
            for outcome in (ELSEWHERE, RIGHT):
                with self.subTest(twin=twin, outcome=outcome):
                    said = gate.refused_like_the_twin([wrong, twin], {key: (outcome, ""), twin["key"]: (FALSE, "")}, lambda _: "one\ntwo",
                                                      lambda _: "")
                    self.assertEqual(key in said, alike)
        # A route may name its twin, and an error that only the wrong program has is a verdict.
        other = result("b", "accept")
        found = {key: (RIGHT, ""), other["key"]: (FALSE, "")}
        told = lambda one: gate.refused_like_the_twin([one, other], found, lambda _: "one\ntwo", lambda _: "s.b")
        self.assertIn(key, told(wrong))
        more = {**wrong, "gti": {**wrong["gti"], "rejection_sites": wrong["gti"]["rejection_sites"] + [
            {"code": "GTI-S2017", "line": 2, "column": 1, "file": {"source": "entry"}}]}}
        self.assertEqual(told(more), {})

    def test_a_program_that_no_checker_accepts_is_named_and_no_pass(self) -> None:
        listed = [{"programs": "*.ref_*", "count": 1, "issue": "#1", "reason": "why"}]
        for today, new, problems, outcome in (("reject", FALSE, 0, gate.REFUSED_BOTH), ("accept", FALSE, 1, FALSE), ("reject", RIGHT, 1, RIGHT)):
            found = {"int/s.ref_a/once": (new, "")}
            with self.subTest(today=today, new=new), contextlib.redirect_stdout(io.StringIO()) as printed:
                said = gate.refused_before_and_after([{"key": "int/s.ref_a/once", "gti": {"kind": today}}], found, listed)
                self.assertEqual((len(said), found["int/s.ref_a/once"][0]), (problems, outcome))
                self.assertEqual("int/s.ref_a/once" in printed.getvalue(), not problems)
        self.assertNotEqual(gate.REFUSED_BOTH, RIGHT)

    def test_each_known_entry_has_a_reason_and_each_reason_an_entry(self) -> None:
        known = json.loads(gate.KNOWN.read_text(encoding="utf-8"))
        reasons = json.loads((gate.DATA / "known_reasons.json").read_text(encoding="utf-8"))
        used = set()
        known.pop("projects")   # Packages outside the generated and hand-written sets. Their entries have no reason yet.
        for name, programs in known.items():
            for program, outcome in programs.items():
                why = [i for i, one in enumerate(reasons) if fnmatchcase(name, one["set"]) and fnmatchcase(program, one["program"]) and one["outcome"] == outcome]
                self.assertTrue(why, f"{name}: {program}: {outcome}")
                used.add(why[0])
        self.assertEqual([one for i, one in enumerate(reasons) if i not in used], [])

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

    def test_counts_the_bodies_itself(self) -> None:
        def said(output: str, source: str = "", emitted: str | None = None) -> str:
            return gate.judge(0, output, source, emitted).kind
        self.assertEqual(said(GOOD, "int main() { return 0; }\n", mir("3 0")), "accept")
        # The checker says that nothing is missing, each time.
        self.assertIn("unaccounted=0", GOOD)
        self.assertEqual(said(GOOD, emitted=mir("3 0", "3 1")), NOT_JUDGED)          # a body with code
        self.assertEqual(said(GOOD, emitted=mir("3 0", empty=("3 1",))), NOT_JUDGED)  # one without, not counted
        self.assertEqual(said(GOOD, "int f(int x) { return x; }\n", mir("3 0")), NOT_JUDGED)  # written, in neither
        self.assertEqual(said(GOOD, emitted=""), NOT_JUDGED)
        self.assertEqual(said(BAD, emitted=mir("3 0", "3 1", "3 2")), NOT_JUDGED)
        omitted = GOOD.replace("program=1", "program=2").replace("omitted=0", "omitted=1")
        self.assertEqual(said(omitted, emitted=mir("3 0")), NOT_JUDGED)
        # Only a constant runs it: a function of the program, or one of the library.
        for file, kind in (("/x/main.gti", NOT_JUDGED), ("<std/meta>", "accept"), ("/x/stdlib/std/meta.gti", "accept")):
            constant = f"region-check constant only: bodies=1\nregion-check constant only: pick ({file}:3) x1\n"
            self.assertEqual(said(GOOD + constant, emitted=mir("3 0")), kind)
            self.assertEqual(said(BAD + constant, emitted=mir("3 0", "3 1")), "reject")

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

    def test_a_reason_counts_as_tested_by_a_unit_case_or_a_program(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            for name, text in (("unit/region_x.cpp", 'check("a drop "\n      "without its place");'),
                               ("unit/other.cpp", '"a task without its value"'),
                               ("region_programs/refuse/x.gti", "//! a task that holds a callable\n// a waker that borrows\n")):
                (Path(folder) / name).parent.mkdir(parents=True, exist_ok=True)
                (Path(folder) / name).write_text(text, encoding="utf-8")
            found = gate.tested_reasons(Path(folder))
            self.assertIn("a drop without its place", found)
            self.assertIn("a task that holds a callable", found)
            self.assertNotIn("a task without its value", found)
            self.assertNotIn("a waker that borrows", found)

    def test_a_forged_case_is_not_a_program(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / "unit").mkdir()
            (Path(folder) / "unit/region_unreached_x.cpp").write_text(
                '\nGTI_UNIT_TEST(one) {\n  return forged("a drop "\n      "without its place", x);\n}\nGTI_UNIT_TEST(two) { return 0; }\n',
                encoding="utf-8")
            self.assertEqual(gate.forged_reasons(Path(folder)), {"a drop without its place": "one"})
            self.assertNotIn("a drop without its place", gate.tested_reasons(Path(folder)))

    def test_each_forged_case_is_listed_and_still_there(self) -> None:
        listed = json.loads(gate.UNPROVEN.read_text(encoding="utf-8"))
        forged = gate.forged_reasons(gate.ROOT / "tests")
        self.assertLessEqual(set(listed["forged"]["proven"]), forged.keys())
        explained = {text for group in listed["no_program"] for text in group["reasons"]}
        self.assertFalse(explained & forged.keys())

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


class BesideAnError(unittest.TestCase):
    """A wrong program that only an internal error of today's compiler stops, and that the new checker would accept."""
    BODY = "beside-error body main [3 1]: {0} instructions=1 points=1\n"
    LINES = ("a.gti:1:1: error["
             + gate.GTI_ICE + "]: Internal compiler error: failed to construct valid MIR.\n"
             "beside-error summary: mir=yes checked=1 accepted={1} rejected={2} unsupported=0 errors=0\n" + BODY +
             "beside-error total: program=1 bodies=1 accepted={1} rejected={2} unsupported=0 skipped-empty=0 skipped-startup=0 "
             "skipped-omitted=0 unaccounted=0 incomplete=0 checks=1 instructions=1 points=1 regions=1 flows=0 loans=0 accesses=1 visits=0 "
             "generate-us=1 solve-us=1 verify-us=1\n")

    def found(self, verdict: str) -> gate.Found:
        output = self.LINES.format(verdict, int(verdict == "accepted"), int(verdict == "rejected"))
        found = gate.judge(1, output)
        found.beside = gate.judge_beside(output)
        return found

    def test_an_acceptance_counts_for_a_wrong_program_only(self) -> None:
        found = self.found("accepted")
        self.assertEqual(found.kind, gate.NOT_JUDGED)
        self.assertEqual(gate.outcome({"expect": "reject"}, [], found), gate.ACCEPTED)
        self.assertEqual(gate.outcome({"expect": "accept"}, [], found), gate.NOT_JUDGED)

    def test_a_pair_that_is_accepted_behind_a_stop_shows_in_the_table(self) -> None:
        pair = {"rust": {"kind": "reject", "relation": False}, "accepted_wrong": [], "elsewhere": False,
                "new": {"kind": "not reached", "codes": [], "behind_refusal": "accept", "beside_error": ""}}
        self.assertEqual(gate.pair_outcome(pair, False), gate.ACCEPTED)
        pair["rust"]["kind"] = "accept"
        self.assertEqual(gate.pair_outcome(pair, False), gate.NOT_JUDGED)

    def test_without_the_lines_nothing_is_known(self) -> None:
        self.assertIsNone(gate.judge_beside("a.gti:1:1: error[GTI-I0001]: Internal compiler error"))


class Coverage(unittest.TestCase):
    KINDS = {"a": "reject", "b": "reject", "c": "accept"}

    def test_a_group_without_a_verdict_on_a_wrong_program_is_a_failure(self):
        for wrong in (UNSUPPORTED, NOT_JUDGED, CRASH):
            self.assertEqual(["coverage: g: 0 of 2 wrong programs are judged"],
                             gate.without_judged("g", self.KINDS, {"a": wrong, "b": UNSUPPORTED, "c": RIGHT}))

    def test_one_verdict_is_enough_and_a_group_of_valid_programs_needs_none(self):
        self.assertEqual([], gate.without_judged("g", self.KINDS, {"a": ACCEPTED, "b": UNSUPPORTED, "c": UNSUPPORTED}))
        self.assertEqual([], gate.without_judged("g", {"c": "accept"}, {"c": UNSUPPORTED}))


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

        def answer(command: list, cwd: Path, seconds: int = 0) -> tuple[int, str]:
            status, said = next(answers[Path(word).stem] for word in command if str(word).endswith(".gti"))
            if status == 0 and str(command[-1]).endswith(".mir"):
                Path(command[-1]).write_text(mir(*re.findall(r"^region-check body .* \[(\d+ \d+)\]", said, re.M)))
            return status, said
        with mock.patch.object(gate, "ROOT", root), mock.patch.object(gate, "DATA", data), \
                mock.patch.object(gate, "KNOWN", data / "known.json"), mock.patch.object(gate, "opened", return_value=[]), \
                mock.patch.object(gate, "invoke", side_effect=answer), \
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

    def test_a_named_rule_about_types_may_stop_a_program(self) -> None:
        type_rule = "region-check NOT JUDGED: refused today: no such operator. GTI-S2003 at x.gti:1:1\nx.gti:1:1: error[GTI-S2003]: no such operator\n"
        known = {"s": {"bad": NOT_JUDGED}}
        for title, entry, listed, status in (("named", {"stopped_by": "GTI-S2003"}, known, 0), ("not known", {"stopped_by": "GTI-S2003"}, {}, 1),
                                             ("another rule", {"stopped_by": "GTI-S2029"}, known, 1), ("not named", {}, known, 1)):
            with self.subTest(title), tempfile.TemporaryDirectory() as folder:
                programs = {"bad": {"expect": "reject", "in": ["f"], **entry}}
                self.assertEqual(self.gate(Path(folder), ["bad"], programs, listed, {"bad": (65, type_rule)})[0], status)

    def test_records_gaps_and_no_hole(self) -> None:
        listed = {"bad": {"expect": "reject"}, "good": {"expect": "accept"}}
        gap = {"bad": (1, BAD), "good": (0, report(("main", "unsupported", 0)))}
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.gate(Path(folder), ["bad", "good"], listed, {}, gap, "--record")[0], 0)
            self.assertEqual(json.loads((Path(folder) / "gate/known.json").read_text()), {"s": {"good": UNSUPPORTED}})
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.gate(Path(folder), ["bad", "good"], listed, {}, {**gap, "bad": (0, GOOD)}, "--record")[0], 1)
            self.assertEqual(json.loads((Path(folder) / "gate/known.json").read_text()), {})

    def test_the_enforcing_compiler_gives_the_verdict(self) -> None:
        ice = "x.gti:1:1: error[GTI-B0001]: Internal compiler error: a shape\n"
        frontend = "f.gti:1:9: error[GTI-S2127]: The bound parameter's region is not declared to outlive.\n"
        beside = "f.gti:1:9: error[GTI-S2017]: borrowed\nf.gti:1:1: error[GTI-S2057]: not a constant\n"
        no_proof = "f.gti:1:5: error[GTI-S2145]: Cannot prove the lifetime requirements of f.\n"
        behind = {"past-refusals": (1, BAD.replace("region-check ", "past-refusal "))}
        for title, today, enforcing, kind, default, functions in (
                ("today's internal error hides nothing", {"": (1, ice)}, (0, report(("f", "accepted", 0), ("main", "accepted", 0))), "accept", "", set()),
                ("nor a wrong program", {"": (1, ice)}, (65, BAD + BORROW), "reject", "", {"f"}),
                ("an error before the bodies is a verdict", {"": (65, frontend)}, (65, frontend), "reject", "", {"f"}),
                ("the report behind it gives a second place", {"": (65, frontend), **behind}, (65, frontend), "reject", "", {"f"}),
                ("an error about types beside it", {"": (65, BAD)}, (65, beside), "reject", "", {"f"}),
                ("no proof is no verdict", {"": (0, GOOD)}, (65, no_proof), "unsupported", "", {"f"}),
                ("an internal error of its own is a crash", {"": (0, GOOD)}, (65, ice), CRASH, "unrelated", set()),
                ("also beside a borrow error", {"": (0, GOOD)}, (65, BAD + BORROW + ice), CRASH, "unrelated", set())):
            def answer(command, cwd):
                words = " ".join(map(str, command))
                if "--emit-mir" in words and command[-1] != os.devnull:
                    Path(command[-1]).write_text(mir("3 0", "3 1"))
                if "NEW=1" in words:
                    return enforcing
                return next((said for word, said in today.items() if word and word in words), today[""])
            with self.subTest(title), tempfile.TemporaryDirectory() as folder, mock.patch.object(gate, "invoke", answer):
                source = Path(folder) / "f.gti"
                source.write_text("int f() { return 1; }\nint main() { return f(); }\n")
                check = gate.Gate(argparse.Namespace(compiler=source, default_setting="NEW=1"))
                found = check.check(source, "all")
                self.assertEqual(found.kind, kind)
                self.assertIn(default, found.default) if default else self.assertEqual(found.default, "")
                self.assertLessEqual(functions, {function for function, _ in found.places})

    def test_an_enforced_pair_is_compared_by_its_functions(self) -> None:
        def pair(new: str, elsewhere: bool = False) -> dict:
            return {"accepted_wrong": False, "elsewhere": elsewhere, "rust": {"kind": "reject", "relation": True},
                    "new": {"kind": new, "codes": ["GTI-S2045"], "enforced": True}}
        self.assertEqual(gate.pair_outcome(pair("reject"), False), RIGHT)
        self.assertEqual(gate.pair_outcome(pair("reject", True), False), ELSEWHERE)
        self.assertEqual(gate.pair_outcome(pair("accept"), False), ACCEPTED)

    def test_an_internal_error_of_an_enforced_pair_is_a_crash_that_no_list_excuses(self) -> None:
        def pair(rust: str, enforced: bool = True, **forms: str) -> dict:
            return {"accepted_wrong": False, "elsewhere": False, "rust": {"kind": rust, "relation": False},
                    **{form: {"kind": kind, "codes": [gate.GTI_ICE] if kind == "ice" else [], "message": "m", "enforced": enforced,
                              "behind_refusal": "", "beside_error": "unsupported"}
                       for form, kind in ({"new": "accept"} | forms).items()}}
        for rust in ("accept", "reject"):
            with self.subTest(rust=rust):
                self.assertEqual(gate.pair_outcome(pair(rust, new="ice"), False), CRASH)
                self.assertEqual(gate.still_valid(pair(rust, new="ice")), CRASH)
                # With the new checker beside today's one the error is today's.
                self.assertEqual(gate.pair_outcome(pair(rust, enforced=False, new="ice"), False), NOT_JUDGED)
        for form in ("new_flat", "new_beside"):
            self.assertEqual(gate.pair_outcome(pair("accept", **{form: "ice"}), False), CRASH)
        self.assertEqual(gate.pair_outcome(pair("accept", new_flat="accept"), False), RIGHT)
        for listed in (NOT_JUDGED, UNSUPPORTED, CRASH):
            self.assertEqual(len(gate.worse("s", {"p": CRASH}, {"p": listed})), 1)
        for expect in ("accept", "reject"):
            self.assertEqual(gate.outcome({"expect": expect}, [], gate.Found(CRASH)), CRASH)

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


class SecondLock(unittest.TestCase):
    def outcome(self, script: str) -> str:
        with tempfile.TemporaryDirectory() as folder:
            program = Path(folder) / "program"
            program.write_text("#!/bin/sh\n" + script, encoding="utf-8")
            program.chmod(0o755)
            return gate.second_lock_outcome(program, start=5, wait=0.5)

    def test_only_a_program_that_stops_after_the_first_line_waits(self):
        self.assertEqual(self.outcome("echo before; exec sleep 30"), "waits")
        self.assertEqual(self.outcome("echo before; echo after"), "returned")
        self.assertEqual(self.outcome("echo before; echo after; exec sleep 30"), "stopped after ['before', 'after']")
        self.assertEqual(self.outcome("echo before; exit 3"), "ended with 3 after ['before']")

    def test_a_program_that_never_starts_is_no_pass(self):
        with tempfile.TemporaryDirectory() as folder:
            program = Path(folder) / "program"
            program.write_text("#!/bin/sh\nexec sleep 30\n", encoding="utf-8")
            program.chmod(0o755)
            self.assertEqual(gate.second_lock_outcome(program, start=0.5, wait=0.5), "stopped after []")




class StrictQualification(unittest.TestCase):
    def test_unrelated_and_internal_errors_do_not_prove_default_rejection(self):
        for text in (OTHER, "x.gti:1:1: error[GTI-B0001]: Internal compiler error\n", BORROW + OTHER):
            self.assertNotEqual(gate.as_default(Found("reject"), 1, text), "")
        self.assertNotEqual(gate.as_default(Found("accept"), 0, BORROW), "")
        self.assertEqual(gate.as_default(Found("reject"), 65, BORROW), "")
        for status in (-1, 2, 124, 127, 130):
            self.assertNotEqual(gate.as_default(Found("reject"), status, BORROW), "")

    def test_explicit_native_diagnostic_is_used_by_shadow_classification(self):
        output = report(("f", "rejected", 7)) + "x.gti:7:1: error[GTI-S2145]: unproven borrow\n"
        self.assertEqual(gate.judge(1, output, diagnostics={"GTI-S2145"}).kind, "reject")
        self.assertEqual(gate.judge(1, output).kind, INVALID)

    def test_native_proof_matches_body_line_and_constraint_in_one_diagnostic(self):
        found = gate.judge(1, report(("f", "rejected", 7)))
        found.report.proofs = {"3 0": "782e677469"}
        right = "/x.gti:7:1: error[GTI-S2127]: unproven borrow\nhelp: region-proof compilation=782e677469 body-kind=3 body-owner=0 verdict=rejected kind=relation-missing borrow-line=0 borrow-column=0 borrow-file=-\n"
        self.assertEqual(gate.as_default(found, 1, right, {"GTI-S2127"}, True), "")
        for text in (right.replace(":7:", ":8:"), right.replace("body-owner=0", "body-owner=1"), right.replace("body-owner=0", "body-owner=01"),
                     right.replace("compilation=782e677469", "compilation=792e677469"),
                     right.replace("kind=relation-missing", "kind=not-static"),
                     right.replace("verdict=rejected kind=relation-missing", "verdict=unsupported\nhelp: region-proof body-owner=1 verdict=rejected kind=relation-missing"),
                     right.replace("body-owner=0", "body-owner=0 body-owner=1"),
                     right.split("help: region-proof")[0] + "y.gti:8:1: error[GTI-S2127]: other\n" + right.split("\n", 1)[1]):
            self.assertNotEqual(gate.as_default(found, 1, text, {"GTI-S2127"}, True), "")

    def test_proof_identity_disambiguates_duplicate_function_names(self):
        text = report(("same", "rejected", 7), ("same", "rejected", 9))
        text = text.replace("region-check body same [3 0]:", "region-check body same [3 0]:")
        # Real reports put each rejection immediately after its own body.
        lines = text.splitlines()
        rejected = [line for line in lines if line.startswith("region-check reject:")]
        lines = [line for line in lines if not line.startswith(("region-check reject:", "region-check origin:"))]
        expanded = []
        for line in lines:
            expanded.append(line)
            if "body same [3 " in line:
                owner = re.search(r"\[3 (\d+)\]", line)[1]
                expanded.append(f"region-check proof: compilation=782e677469 body-kind=3 body-owner={owner} verdict=rejected")
                expanded.append(rejected[int(owner)])
                expanded.append("region-check origin: borrow-file=-")
        found = gate.judge(1, "\n".join(expanded))
        missing = [line for line in expanded if not (line.startswith("region-check reject:") and "line=9 " in line)]
        self.assertEqual(gate.judge(1, "\n".join(missing)).kind, NOT_JUDGED)
        mixed = "\n".join(expanded).replace("compilation=782e677469 body-kind=3 body-owner=1", "compilation=792e677469 body-kind=3 body-owner=1")
        self.assertEqual(gate.judge(1, mixed).kind, NOT_JUDGED)
        self.assertEqual([r.body for r in found.report.rejections], ["3 0", "3 1"])
        first = "/x.gti:7:1: error[GTI-S2127]: borrow\nhelp: region-proof compilation=782e677469 body-kind=3 body-owner=0 verdict=rejected kind=relation-missing borrow-line=0 borrow-column=0 borrow-file=-\n"
        second = first.replace(":7:", ":9:").replace("body-owner=0", "body-owner=1")
        self.assertEqual(gate.as_default(found, 1, first + second, {"GTI-S2127"}, True), "")
        self.assertNotEqual(gate.as_default(found, 1, first + second.replace("body-owner=1", "body-owner=0"), {"GTI-S2127"}, True), "")

    def test_partial_or_contradictory_proof_inventory_is_unjudged(self):
        good = GOOD + "region-check proof: compilation=782e677469 body-kind=3 body-owner=0 verdict=accepted\n"
        self.assertEqual(gate.judge(0, good).kind, "accept")
        for text in (good + good.splitlines()[-1] + "\n", good.replace("proof: compilation=782e677469", "proof: compilation=invalid"),
                     good.replace("verdict=accepted", "verdict=rejected"), BAD + good.splitlines()[-1] + "\n"):
            self.assertEqual(gate.judge(0, text).kind, NOT_JUDGED)

    def test_unsupported_body_requires_its_reason(self):
        found = gate.judge(0, report(("main", "unsupported", 0)))
        found.report.proofs = {"3 0": "782e677469"}
        good = "x.gti:3:1: error[GTI-S2145]: unproven borrow\nhelp: region-proof compilation=782e677469 body-kind=3 body-owner=0 verdict=unsupported\n"
        self.assertEqual(gate.as_default(found, 1, good, {"GTI-S2145"}, True), "")
        self.assertNotEqual(gate.as_default(found, 1, good.replace("verdict=unsupported", "verdict=rejected"), {"GTI-S2145"}, True), "")
        self.assertNotEqual(gate.as_default(Found(NOT_JUDGED), 1, good, {"GTI-S2145"}, True), "")

    def test_known_exceptions_and_unknown_results_never_qualify(self):
        for what in (UNSUPPORTED, NOT_JUDGED, FALSE, "new unknown verdict"):
            self.assertTrue(gate.worse("set", {"program": what}, {"program": what}, strict=True))
        self.assertFalse(gate.worse("set", {"program": RIGHT}, {}, strict=True))

    def test_inventory_is_identity_based_and_not_just_a_count(self):
        self.assertFalse(gate.inventory_problems("route", {"a", "b"}, ["b", "a"]))
        problems = gate.inventory_problems("route", {"a", "b"}, ["a", "a"])
        self.assertEqual(len(problems), 2)
        self.assertTrue(any("missing" in problem for problem in problems))
        self.assertTrue(any("repeated" in problem for problem in problems))

    def test_unconfirmed_acceptance_is_not_a_correct_pair(self):
        result = {"rust": {"kind": "accept"}, "new": {"kind": "accepted, bodies not confirmed"}, "accepted_wrong": []}
        self.assertEqual(gate.pair_outcome(result, False), NOT_JUDGED)

    def test_reviewed_decision_pins_exact_sources_and_completed_outcomes(self):
        source, rust = "gti source", "rust source"
        decision = {"key": "a/b/route/c/d/e", "gti_sha256": gate.hashlib.sha256(source.encode()).hexdigest(),
                    "rust_sha256": gate.hashlib.sha256(rust.encode()).hexdigest(),
                    "outcomes": {"gti": "accept", "rust": "reject"}, "rationale": "different language rule", "review": "review-reference"}
        result = {"key": decision["key"], "new": {"kind": "accept"}, "rust": {"kind": "reject"}}
        self.assertTrue(gate.decision_matches(result, decision, source, rust))
        for changed in (result | {"new": {"kind": "accepted, bodies not confirmed"}}, result | {"elsewhere": True},
                        result | {"accepted_wrong": ["f"]}, result | {"key": "other"}):
            self.assertFalse(gate.decision_matches(changed, decision, source, rust))
        self.assertFalse(gate.decision_matches(result, decision, source + " changed", rust))
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "decisions.json"
            path.write_text(json.dumps([decision]))
            self.assertEqual(gate.load_decisions(path), {decision["key"]: decision})
            for invalid in ([decision, decision], [decision | {"review": ""}], [decision | {"outcomes": {"gti": "unsupported", "rust": "reject"}}]):
                path.write_text(json.dumps(invalid))
                with self.assertRaises(ValueError):
                    gate.load_decisions(path)

    def test_every_run_names_what_may_differ_from_rustc(self):
        with tempfile.TemporaryDirectory() as folder:
            compiler, path = Path(folder) / "gti", Path(folder) / "decisions.json"
            compiler.touch()
            path.write_text((gate.DATA / "decisions.json").read_text(encoding="utf-8"), encoding="utf-8")
            listed = json.loads(path.read_text(encoding="utf-8"))
            self.assertTrue(all(one["review"].startswith("written argument, evidence.md: ") for one in listed))
            for judged in (set(), {listed[0]["key"]}):
                check = gate.Gate(argparse.Namespace(compiler=compiler, decisions=path))
                check.decided = judged
                with contextlib.redirect_stdout(io.StringIO()) as out:
                    check.print_decisions()
                self.assertIn(f"{len(listed)} programs that GTI accepts and rustc refuses, {len(judged)} of them judged", out.getvalue())
                for one in listed:
                    self.assertIn(f"{one['key']} ({one['review']})", out.getvalue())

    def test_strict_options_cannot_select_or_record(self):
        for option in (["--record"], ["--only", "valid"]):
            with self.assertRaises(SystemExit) as caught, contextlib.redirect_stderr(io.StringIO()):
                gate.main(["--compiler", "/no/compiler", "--strict", *option])
            self.assertEqual(caught.exception.code, 2)

    def test_downstream_failure_cannot_be_replaced_with_a_successful_summary(self):
        with tempfile.TemporaryDirectory() as folder:
            compiler = Path(folder) / "gti"
            compiler.touch()
            args = argparse.Namespace(compiler=compiler, only=["past bugs"], output=None, jobs=1)
            check = gate.Gate(args)
            output = "1 programs\n  0 of the 1 judged programs that must be rejected are accepted\n"
            def run(command, **kwargs):
                Path(command[command.index("--json") + 1]).write_text(json.dumps({"problems": [], "inventory": ["a"]}))
                return gate.subprocess.CompletedProcess(command, 1, output, "")
            with mock.patch.object(gate.subprocess, "run", side_effect=run), contextlib.redirect_stdout(io.StringIO()):
                check.reports()
            self.assertTrue(any("process exited 1" in problem for problem in check.problems))

    def test_missing_structured_report_cannot_pass(self):
        with tempfile.TemporaryDirectory() as folder:
            compiler = Path(folder) / "gti"
            compiler.touch()
            check = gate.Gate(argparse.Namespace(compiler=compiler, only=["past bugs"], output=None, jobs=1))
            output = "1 programs\n  0 of the 1 judged programs that must be rejected are accepted\n"
            with mock.patch.object(gate.subprocess, "run", return_value=gate.subprocess.CompletedProcess([], 0, output, "")), contextlib.redirect_stdout(io.StringIO()):
                check.reports()
            self.assertIn("past bugs: no complete structured result", check.problems)


class ReviewRegressions(unittest.TestCase):
    def test_judged_and_other_instance_partition_matches_totals(self):
        def fact(address, coverage, omitted="no"):
            kind, owner = address.split()
            tag = "instance" if coverage == "judged" else "other-instance"
            return f"region-check {tag}: body-kind={kind} body-owner={owner} file=612e677469 offset=0 instance=616263 constant=no omitted={omitted} coverage={coverage}\n"
        judged = fact("3 0", "judged")
        extras = fact("0 0", "empty") + fact("7 0", "startup") + fact("3 9", "external")
        text = GOOD.replace("program=1", "program=3").replace("skipped-empty=0", "skipped-empty=1").replace("skipped-startup=0", "skipped-startup=1") + judged + extras
        parsed = gate.region_check.read(text)
        gate.region_check.audit_instances(parsed)
        self.assertEqual(set(parsed.instances), {"3 0"})
        self.assertEqual(len(parsed.other_instances), 3)
        for invalid in (text + fact("3 0", "external"), text.replace("coverage=empty", "coverage=external"),
                        text.replace("coverage=startup", "coverage=empty"), text.replace("coverage=external", "coverage=unknown"),
                        text.replace("omitted=no coverage=external", "omitted=yes coverage=external"),
                        text.replace(judged, "")):
            with self.assertRaises(gate.region_check.NotJudged):
                gate.region_check.read(invalid)
        omitted = text.replace("program=3", "program=4").replace("skipped-omitted=0", "skipped-omitted=1") + fact("3 8", "omitted", "yes")
        parsed = gate.region_check.read(omitted)
        self.assertEqual(parsed.omitted, 1)
        with self.assertRaisesRegex(gate.region_check.NotJudged, "omitted"):
            gate.region_check.audit_instances(parsed)
        with self.assertRaises(gate.region_check.NotJudged):
            gate.region_check.read(omitted.replace("coverage=omitted", "coverage=external"))
        unjudged = gate.region_check.read(text)
        unjudged.other_instances["3 9"]["coverage"] = "unjudged"
        unjudged.program += 1
        with self.assertRaisesRegex(gate.region_check.NotJudged, "unjudged"):
            gate.region_check.audit_instances(unjudged)
        incomplete = gate.region_check.read(text)
        incomplete.incomplete = 1
        with self.assertRaisesRegex(gate.region_check.NotJudged, "incomplete"):
            gate.region_check.audit_instances(incomplete)

    def test_evaluated_constant_with_own_judgment_needs_no_runtime_twin(self):
        facts = "region-check instance: body-kind=3 body-owner=0 file=612e677469 offset=0 instance=616263 constant=yes omitted=no coverage=judged\n"
        parsed = gate.region_check.read(GOOD + facts)
        gate.region_check.audit_instances(parsed)
        with tempfile.TemporaryDirectory() as folder:
            compiler = Path(folder) / "compiler"
            compiler.touch()
            check = gate.Gate(argparse.Namespace(compiler=compiler, only=["*"], strict=True, record=False, output=None))
            check.note(parsed)
            with contextlib.redirect_stdout(io.StringIO()):
                check.library_constants()
            self.assertEqual(check.problems, [])
        parsed.missing_constants.append({"file": "612e677469", "offset": "9"})
        with self.assertRaisesRegex(gate.region_check.NotJudged, "constant"):
            gate.region_check.audit_instances(parsed)

    def test_negative_probe_parser_failure_never_proves_unknown_handling(self):
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "entry.gti"
            file.write_text("int main() { return 0; }")
            args = argparse.Namespace(compiler=file, only=["*"], strict=True, default_setting="", default_diagnostic=[])
            check = gate.Gate(args)
            with mock.patch.object(gate, "invoke", return_value=(65, "region-check NOT JUDGED: incomplete\n")), mock.patch.object(check, "compile", return_value=(65, OTHER)):
                found = check.check(file, "all", negative_probe=True)
            self.assertTrue(found.default)
            self.assertTrue(check.problems)

    def test_retained_error_metadata_must_match_the_actual_site(self):
        with tempfile.TemporaryDirectory() as folder:
            compiler = Path(folder) / "compiler"
            compiler.touch()
            check = gate.Gate(argparse.Namespace(compiler=compiler, strict=True, default_setting=""))
            entry = {"program": "sample", "code": "GTI-S2045", "text": "lifetime", "lines": [7]}
            with mock.patch.object(check, "compile", return_value=(65, "sample.gti:9:1: error[GTI-S2045]: lifetime\n")):
                problems = check.programs_of_old_errors([entry])
            self.assertIn("old_errors/sample: exact diagnostic code/source/sites differ", problems)

    def test_mixed_native_decisions_and_origin_file_collision(self):
        output = report(("f", "rejected", 7), ("g", "unsupported", 0))
        output = output.replace("column=1 file=", "column=1 borrow-line=2 borrow-column=3 file=").replace("borrow-file=-", "borrow-file=612e677469")
        found = gate.judge(1, output)
        found.report.proofs = {"3 0": "782e677469", "3 1": "782e677469"}
        error = "/x.gti:7:1: error[GTI-S2127]: rejected\nhelp: region-proof compilation=782e677469 body-kind=3 body-owner=0 verdict=rejected kind=relation-missing borrow-line=2 borrow-column=3 borrow-file=612e677469\n"
        unsupported = "/x.gti:8:1: error[GTI-S2145]: incomplete\nhelp: region-proof compilation=782e677469 body-kind=3 body-owner=1 verdict=unsupported\n"
        self.assertEqual(gate.as_default(found, 65, error + unsupported, strict=True), "")
        for bad in (error, unsupported, error + unsupported.replace("GTI-S2145", "GTI-S2127"),
                    (error + unsupported).replace("borrow-file=612e677469", "borrow-file=622e677469")):
            self.assertTrue(gate.as_default(found, 65, bad, strict=True))

    def test_constant_keys_are_not_reconstructed_from_display_text(self):
        with tempfile.TemporaryDirectory() as folder:
            compiler = Path(folder) / "compiler"
            compiler.touch()
            check = gate.Gate(argparse.Namespace(compiler=compiler, only=["*"], strict=True, record=False, output=None))
            check.constants = {("view", "read"): 1}
            with contextlib.redirect_stdout(io.StringIO()):
                check.library_constants()
            self.assertTrue(check.problems)
            self.assertIn('library constants', check.evidence)

    def test_origin_must_be_adjacent_unique_and_hex(self):
        for output in (BAD + "region-check origin: borrow-file=61\n",
                       BAD.replace("borrow-file=-", "borrow-file=GG"),
                       BAD.replace("borrow-file=-", "borrow-file=- borrow-file=61")):
            self.assertEqual(gate.judge(1, output).kind, NOT_JUDGED)

    def test_instance_facts_have_explicit_address_and_source_identity(self):
        facts = "region-check instance: body-kind=3 body-owner=0 file=612e677469 offset=0 instance=616263 constant=no omitted=no coverage=judged\n"
        parsed = gate.region_check.read(GOOD + facts)
        self.assertEqual(parsed.instances["3 0"]["file"], "612e677469")
        for invalid in (facts + facts, facts.replace("owner=0", "owner=99"), facts.replace("constant=no", "constant=maybe"), facts.replace("instance=616263", "instance=GG")):
            self.assertEqual(gate.judge(0, GOOD + invalid).kind, NOT_JUDGED)

    def test_ignored_import_input_is_not_omitted_from_provenance(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "stdlib").mkdir()
            (root / "stdlib" / "hidden.gti").write_text("int hidden;\n")
            with mock.patch.object(gate.subprocess, "run", return_value=gate.subprocess.CompletedProcess([], 0, b"", b"")):
                with self.assertRaises(ValueError):
                    gate.source_inventory(root, ("stdlib",))

    def test_strict_report_cannot_override_an_inspection_gap_or_omission(self):
        self.assertEqual(gate.judge(0, GOOD + "region-check NOT JUDGED: incomplete\n", strict=True).kind, NOT_JUDGED)
        omitted = BAD.replace("program=2", "program=3").replace("omitted=0", "omitted=1")
        self.assertEqual(gate.judge(0, omitted, strict=True).kind, NOT_JUDGED)
        self.assertEqual(gate.judge(1, report(("f", "accepted", 0), word="past-refusal"), strict=True).kind, NOT_JUDGED)

    def test_native_proofs_are_exact_and_unique_not_quoted_source(self):
        found = gate.judge(1, report(("f", "rejected", 7)))
        found.report.proofs = {"3 0": "782e677469"}
        note = "help: region-proof compilation=782e677469 body-kind=3 body-owner=0 verdict=rejected kind=relation-missing borrow-line=0 borrow-column=0 borrow-file=-\n"
        good = "/x.gti:7:1: error[GTI-S2127]: borrow\n" + note
        self.assertEqual(gate.as_default(found, 65, good, {"GTI-S2127"}, True), "")
        for invalid in (good.replace(":7:1:", ":7:2:"), good + note, good + good,
                        good + "/x.gti:9:1: error[GTI-S2127]: other\n", good.replace("help:", "  7 | help:")):
            self.assertNotEqual(gate.as_default(found, 65, invalid, {"GTI-S2127"}, True), "")

    def test_distinct_borrow_origins_at_same_error_site(self):
        text = report(("f", "rejected", 7))
        original = next(line for line in text.splitlines() if line.startswith("region-check reject:"))
        first = original.replace(" file=", " borrow-line=2 borrow-column=4 file=") + "\nregion-check origin: borrow-file=612e677469"
        second = original.replace(" file=", " borrow-line=3 borrow-column=5 file=")
        found = gate.judge(1, text.replace(original, first + "\n" + second).replace("region-check origin: borrow-file=-", "region-check origin: borrow-file=612e677469"))
        found.report.proofs = {"3 0": "782e677469"}
        one = "/x.gti:7:1: error[GTI-S2127]: proof\nhelp: region-proof compilation=782e677469 body-kind=3 body-owner=0 verdict=rejected kind=relation-missing borrow-line=2 borrow-column=4 borrow-file=612e677469\n"
        two = one.replace("borrow-line=2 borrow-column=4", "borrow-line=3 borrow-column=5")
        self.assertEqual(gate.as_default(found, 65, one + two, strict=True), "")
        self.assertTrue(gate.as_default(found, 65, one + one, strict=True))
        self.assertTrue(gate.as_default(found, 65, one + two.replace("borrow-column=5", "borrow-column=6"), strict=True))

    def test_native_code_must_match_verdict(self):
        for verdict, code, other in (("rejected", "GTI-S2127", "GTI-S2145"),
                                     ("unsupported", "GTI-S2145", "GTI-S2127")):
            found = gate.judge(1, report(("f", verdict, 7)))
            found.report.proofs = {"3 0": "782e677469"}
            kind = " kind=relation-missing borrow-line=0 borrow-column=0 borrow-file=-" if verdict == "rejected" else ""
            text = f"/x.gti:7:1: error[{code}]: proof\nhelp: region-proof compilation=782e677469 body-kind=3 body-owner=0 verdict={verdict}{kind}\n"
            self.assertEqual(gate.as_default(found, 65, text, strict=True), "")
            self.assertTrue(gate.as_default(found, 65, text.replace(code, other), strict=True))

    def test_body_evidence_keeps_compilation_context_and_mode(self):
        with tempfile.TemporaryDirectory() as folder:
            first, second = Path(folder) / "first.gti", Path(folder) / "second.gti"
            first.write_text("int main() { return 0; }", encoding="utf-8")
            second.write_bytes(first.read_bytes())
            self.assertNotEqual(gate.body_evidence_key(first, "all"), gate.body_evidence_key(second, "all"))
            self.assertNotEqual(gate.body_evidence_key(first, "all"), gate.body_evidence_key(first, "all,past-refusals"))

    def test_shadow_duplicate_fields_cannot_qualify(self):
        duplicate = GOOD.replace("accepted=1", "accepted=1 accepted=1", 1)
        self.assertEqual(gate.judge(0, duplicate, strict=True).kind, NOT_JUDGED)

    def test_rule_diagnostic_does_not_excuse_signal(self):
        self.assertTrue(gate.rule_fails("GTI-S2061", (-9, {"GTI-S2061"}), (0, set())))

if __name__ == "__main__":
    unittest.main()
