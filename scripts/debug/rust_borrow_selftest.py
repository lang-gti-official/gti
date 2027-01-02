#!/usr/bin/env python3
"""Check that the Rust borrow comparison detects what it claims to detect.

The comparison itself needs rustc and is run by hand. These checks drive its
decisions with recorded messages and stand-in compilers, so they need neither
rustc nor a GTI build. `selftest.py` runs them.
"""

from __future__ import annotations

import ast
from collections import Counter
import contextlib
import io
from itertools import combinations
import os
from dataclasses import replace
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_breaks as breaks
from debug import memory_check
from debug import rust_borrow_comparison as comparison
from debug.rust_borrow_comparison import REJECT, Verdict
from debug import rust_borrow_model as model
from debug import rust_borrow_shapes as shapes
from debug.borrow_reports_selftest import MIR, SOURCE, report


class ModelTest(unittest.TestCase):
    def test_every_case_renders_and_round_trips(self) -> None:
        keys = set()
        for case in model.cases():
            self.assertEqual(model.parse_key(case.key), case)
            keys.add(case.key)
            for text in model.render(case):
                self.assertEqual(text.count("{"), text.count("}"), case.key)
                # `name{}` and ` {}` are GTI; anything else is a hole nobody filled.
                self.assertNotRegex(text, r"(?<![\w \"])\{\}", case.key)
        self.assertGreater(len(keys), 5000)

    def test_every_axis_value_is_used(self) -> None:
        crossed = [c for c in model.cases() if c.route in model.ROUTES]
        used = [set(column) for column in zip(*(c.key.split("/") for c in crossed))]
        self.assertEqual(used, [set(model.OWNERS), set(model.HOLDERS), set(model.ROUTES),
                                set(model.CONTROLS), set(model.EVENTS), {*model.USES, model.CALLED}])

    def test_a_read_that_crashes_is_also_made_in_a_function(self) -> None:
        chosen = set(model.cases())
        called = {case for case in chosen if case.use == model.CALLED}
        self.assertTrue(called)
        for case in called:
            self.assertIn(replace(case, use="value"), chosen)
            self.assertRegex(model.render(case).gti, r"int first\((.|\n)*seen = first\(out")
            self.assertRegex(model.render(case).rust, r"fn first\((.|\n)*seen = first\(&out")
        self.assertRaises(ValueError, model.parse_key, "int/class/push/once/none/called")

    def test_every_shape_is_covered_in_pairs(self) -> None:
        chosen = list(model.shape_cases())
        self.assertEqual(len(chosen), len(set(chosen)))
        self.assertEqual({case.route for case in chosen}, set(shapes.VARIANTS))
        for name in ("drop_reads", "store_into_capture", "mut_in_object"):
            variants = [v for v in shapes.VARIANTS if v.startswith(name + ".")
                        and not shapes.VARIANTS[v].never]
            pairs = lambda cases: {pair for case in cases for pair in
                                   combinations(enumerate(case.key.split("/")), 2)}
            wanted = pairs(model._choices(variants))
            self.assertLessEqual(wanted, pairs(chosen))

    def test_a_raw_twin_has_no_borrow(self) -> None:
        for case in model.shape_cases():
            if twin := model.render_raw(case):
                self.assertIn("raw_", twin, case.key)
                self.assertNotIn("string_view text", twin, case.key)

    def test_unknown_and_inadmissible_keys_are_refused(self) -> None:
        for key in ("int/class/push/once/none", "int/class/push/once/none/other",
                    "int/class/push/once/move/value", "int/enum/assign/once/none/value",
                    # The loop alone is wrong, so the event would be a second fault.
                    "string/class/drop_through_mut.writes/loop/move/whole",
                    "string/class/drop_through_mut.writes/loop/write_after_use/whole",
                    "int/class/mut_in_object.through_function/loop/read/value"):
            with self.assertRaises((ValueError, TypeError)):
                model.parse_key(key)

    def test_the_event_changes_both_programs(self) -> None:
        quiet = model.render(model.parse_key("string/class/push/once/none/value"))
        write = model.render(model.parse_key("string/class/push/once/write/value"))
        self.assertNotEqual(quiet.gti, write.gti)
        self.assertNotEqual(quiet.rust, write.rust)



class ReplayTest(unittest.TestCase):
    def record(self, code=0):
        return {"key": "case", "gti_sha256": "a" * 64, "rust_sha256": "b" * 64, "executed_sha256": "c" * 64,
                "gti": {"kind": "accept"}, "new": {"kind": "accept"}, "rust": {"kind": "accept"},
                "execution": {side: {opt: {"build_status": 0, "run_status": code} for opt in ("O0", "O3")}
                              for side in ("previous", "candidate")}}

    def check(self, r, review=None, inputs=None):
        return comparison.borrow_replay.assess(r, inputs or {"compiler": 1}, comparison.audit_classes(r), review)

    def approval(self, record, expected_exit=None):
        assessment = self.check(record)
        return {"key": record["key"], "evidence_sha256": assessment["evidence_sha256"],
                "reasons": {tag: "The entry function returns the number of items." for tag in assessment["unresolved"]},
                "review": "independent review 1", "expected_exit": expected_exit}

    def test_requires_matching_execution_at_both_levels(self):
        r = self.record(4)
        review = self.approval(r, 4)
        self.assertTrue(self.check(r)["unresolved"])
        self.assertEqual(self.check(r, review)["review"], review)
        self.assertIsNone(self.check(r, dict(review, expected_exit=3))["review"])
        for bad in (None, -1, 126, 139, True, 2, 0):
            r["execution"]["candidate"]["O3"]["run_status"] = bad
            self.assertIsNone(self.check(r, review)["review"])
            self.assertIsNone(self.check(r, self.approval(r, 4))["review"])
        del r["execution"]["candidate"]["O3"]
        self.assertIsNone(self.check(r, self.approval(r, 4))["review"])

    def test_rustc_sites_must_be_recorded_for_each_rejection(self):
        source = "fn main() { let p = 1; }"
        output = "error[E0597]: `p` does not live long enough\n  --> pair.rs:1:21\n"
        result = comparison.classify_rust(1, output, source)
        self.assertEqual(result.rejection_sites, [{"line": 1, "column": 21, "code": "E0597",
                         "file": {"source": "entry", "sha256": comparison.digest(source)}}])
        self.assertIsNone(comparison.classify_rust(1, output + "error[E0597]: other", source).rejection_sites)

    def test_exact_evidence_only(self):
        r = self.record()
        r["approximate"] = "a different representation"
        review = self.approval(r)
        self.assertEqual(self.check(r, review)["review"], review)
        for key in ("key", "gti_sha256", "rust_sha256", "executed_sha256", "approximate"):
            self.assertIsNone(self.check(dict(r, **{key: "changed"}), review)["review"])
        self.assertIsNone(self.check(r, review, {"compiler": 2})["review"])
        for verdict in ("unsupported", "ice", "not reached", "reject"):
            changed = dict(r, new={"kind": verdict})
            self.assertIsNone(self.check(changed, self.approval(changed))["review"])

    def test_old_new_difference_needs_original_sites(self):
        r = self.record()
        del r["execution"]["previous"]
        r["gti"] = {"kind": "reject", "codes": ["GTI-S2017"]}
        self.assertIsNone(self.check(r, self.approval(r))["review"])
        r["gti"]["primary_codes"] = ["GTI-S2017"]
        r["gti"]["rejection_sites"] = [{"line": 14, "column": 2, "code": "GTI-S2017",
                                      "file": {"source": "entry", "sha256": r["gti_sha256"]}}]
        review = self.approval(r)
        self.assertEqual(self.check(r, review)["review"], review)
        r["gti"]["rejection_sites"][0]["column"] += 1
        self.assertIsNone(self.check(r, review)["review"])

    def test_primary_codes_keep_repeated_unlocated_errors(self):
        output = ("pair.gti:1:1: error[GTI-S2017]: conflict\n"
                  "error[GTI-S2017]: another conflict\n")
        verdict = comparison.classify_gti(65, output)
        self.assertEqual(verdict.codes, ["GTI-S2017"])
        self.assertEqual(verdict.primary_codes, ["GTI-S2017", "GTI-S2017"])

    def test_site_identity_binds_the_concrete_judged_body(self):
        rc = comparison.region_check
        report = rc.Report(True, {"rejected": 1})
        report.rejections = [rc.Rejection("relation-missing", "use", "program.gti", 1, "3 4", 2)]
        report.bodies = {"3 4": ("use", "rejected")}
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder)/"program.gti"
            source.write_text("int use() { return 1; }")
            with self.assertRaises(ValueError):
                rc.rejection_evidence(report, source)
            report.instances["3 4"] = {"coverage": "judged", "file": str(source).encode().hex(),
                                      "instance": b"3:instance1".hex(), "offset": "4", "constant": "no"}
            first = rc.rejection_evidence(report, source)
            report.instances["3 4"]["instance"] = b"3:instance2".hex()
            self.assertNotEqual(first, rc.rejection_evidence(report, source))
            self.assertEqual(first[0]["identity"]["declaration"]["source"], "entry")

    def test_bad_or_incomplete_sites_cannot_be_reviewed(self):
        r = self.record()
        source = {"source": "entry", "sha256": r["gti_sha256"]}
        old = r["gti"] = {"kind": "reject", "codes": ["GTI-S2017"],
                          "primary_codes": ["GTI-S2017"], "rejection_sites": []}
        site = {"code": "GTI-S2017", "file": source, "line": 1, "column": 2}
        for incomplete in (dict(file={"source": "-"}), dict(column=0), dict(line=None),
                           dict(code="GTI-S2045"), dict(file=dict(source, sha256="0"*64))):
            old["rejection_sites"] = [site | incomplete]
            self.assertIn("previous:missing_rejection_sites", self.check(r)["unresolved"])
        old["primary_codes"].append("GTI-S2017")
        old["rejection_sites"] = [site]
        self.assertIsNone(self.check(r, self.approval(r))["review"])
        old["rejection_sites"].append(site)
        self.assertIsNotNone(self.check(r, self.approval(r))["review"])

    def test_instance_and_changed_location_require_exact_review(self):
        r = self.record()
        source = {"source": "entry", "sha256": r["gti_sha256"]}
        site = {"file": source, "line": 2, "column": 4}
        def rejection(code, site):
            return {"kind": "reject", "codes": [code], "primary_codes": [code], "rejection_sites": [site]}
        r["gti"] = rejection("GTI-S2017", dict(site, code="GTI-S2017"))
        identity = {"body": "3 1", "declaration": source, "offset": 4,
                    "constant": "no", "instance": "3:one"}
        current = dict(site, identity=identity, kind="written-while-borrowed")
        r["new"] = rejection(current["kind"], current)
        r["rust"] = rejection("E0597", dict(site, code="E0597",
                                file=dict(source, sha256=r["rust_sha256"])))
        self.assertFalse(self.check(r)["unresolved"])
        for key in ("line", "column"):
            current[key] += 1
            self.assertIn("rejection_placement_requires_exact_review", self.check(r)["unresolved"])
            current[key] -= 1
        current["kind"] = "lifetime-too-short"
        r["new"] = rejection(current["kind"], current)
        approval = self.approval(r)
        self.assertIn("rejection_placement_requires_exact_review", approval["reasons"])
        self.assertIsNotNone(self.check(r, approval)["review"])
        identity["instance"] = "3:another"
        self.assertIsNone(self.check(r, approval)["review"])
        del identity["body"]
        self.assertIn("candidate:missing_rejection_sites", self.check(r)["unresolved"])

    def test_replay_review_cannot_approve_language_disagreements_or_crashes(self):
        r = self.record(1)
        approval = self.approval(r, 1)
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "reviews.json"
            file.write_text(json.dumps([approval]))
            self.assertEqual(comparison.borrow_replay.load_reviews(file), {"case": approval})
            for invalid in ([approval, approval], [dict(approval, reasons={"candidate_rust_disagreement_requires_review": "why"})],
                            [dict(approval, review="")], [dict(approval, expected_exit=139)], [dict(approval, expected_exit=True)]):
                file.write_text(json.dumps(invalid))
                with self.assertRaises(ValueError):
                    comparison.borrow_replay.load_reviews(file)

    def test_reviewed_decision_pins_exact_sources_and_completed_outcomes(self):
        source, rust = "gti source", "rust source"
        decision = {"key": "a/b/route/c/d/e", "gti_sha256": comparison.borrow_replay.hashlib.sha256(source.encode()).hexdigest(),
                    "rust_sha256": comparison.borrow_replay.hashlib.sha256(rust.encode()).hexdigest(),
                    "outcomes": {"gti": "accept", "rust": "reject"}, "rationale": "different language rule", "review": "review-reference"}
        result = {"key": decision["key"], "new": {"kind": "accept"}, "rust": {"kind": "reject"}}
        self.assertTrue(comparison.borrow_replay.decision_matches(result, decision, source, rust))
        for changed in (result | {"new": {"kind": "accepted, bodies not confirmed"}}, result | {"elsewhere": True},
                        result | {"accepted_wrong": ["f"]}, result | {"key": "other"}):
            self.assertFalse(comparison.borrow_replay.decision_matches(changed, decision, source, rust))
        self.assertFalse(comparison.borrow_replay.decision_matches(result, decision, source + " changed", rust))
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "decisions.json"
            path.write_text(json.dumps([decision]))
            self.assertEqual(comparison.borrow_replay.load_decisions(path), {decision["key"]: decision})
            for invalid in ([decision, decision], [decision | {"review": ""}], [decision | {"outcomes": {"gti": "unsupported", "rust": "reject"}}]):
                path.write_text(json.dumps(invalid))
                with self.assertRaises(ValueError):
                    comparison.borrow_replay.load_decisions(path)


class VerdictTest(unittest.TestCase):
    def test_execution_audit_never_promotes_unknown_or_unreviewed_results(self):
        record = {"gti": {"kind": "accept"}, "new": {"kind": "accept"}, "rust": {"kind": "accept"},
                  "execution": {side: {"build_status": 0, "run_status": 0} for side in ("previous", "candidate")}}
        self.assertIn("candidate:execution_build_failed_or_missing", comparison.audit_classes(record))
        record["execution"] = {side: {level: run.copy() for level in ("O0", "O3")}
                               for side, run in record["execution"].items()}
        self.assertEqual(comparison.audit_classes(record), ["completed_exact_comparison"])
        unknown = dict(record, new={"kind": "unsupported"})
        self.assertIn("new:unsupported", comparison.audit_classes(unknown, reviewed=True))
        disagreement = dict(record, rust={"kind": "reject"})
        self.assertIn("candidate_rust_disagreement_requires_review", comparison.audit_classes(disagreement))
        self.assertNotIn("candidate_rust_disagreement_requires_review", comparison.audit_classes(disagreement, reviewed=True))
        record["execution"]["candidate"]["O0"]["run_status"] = 4
        self.assertIn("candidate:execution_requires_result_oracle", comparison.audit_classes(record))
        record["execution"]["candidate"]["O3"]["build_status"] = 65
        self.assertIn("candidate:execution_build_failed_or_missing", comparison.audit_classes(record))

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
        self.assertEqual(self.gti(-11), "crash")
        self.assertEqual(self.gti(139, "GTI-S2017"), "crash")

    def test_rust(self) -> None:
        self.assertEqual(self.rust(0), "accept")
        self.assertEqual(self.rust(1, "error[E0597]: `x` does not live long enough",
                                   "error: aborting due to 1 previous error"), "reject")
        self.assertEqual(self.rust(1, "error: lifetime may not live long enough"), "reject")
        self.assertEqual(self.rust(1, "error[E0309]: the parameter type `T` may not live long enough"), "reject")
        self.assertEqual(self.rust(1, "error[E0308]: mismatched types"), "other")
        self.assertEqual(self.rust(1, "error[E0597]: `x`", "error[E0308]: mismatched"), "other")
        self.assertEqual(self.rust(1), "other")

    def test_body_header_suffixes(self) -> None:
        accepted = (
            "int f()", "int f() mut override const &&", "int f() &",
            "[](int x) -> int", "int f() requires Trait<T>",
            "int f() -> Result<T> requires (Trait<T>) && Other<T>",
            "A(int v) : v(v)", "int f() mutconst", "int f()\nconst",
        )
        rejected = ("class A", "int f() unrelated", "int f() ->",
                    "int f() requires", "int f() mut trailing",
                    "int f() -> Type(unclosed")
        for header in accepted:
            with self.subTest(header=header):
                self.assertTrue(model._body_header_suffix(header))
        for header in rejected:
            with self.subTest(header=header):
                self.assertFalse(model._body_header_suffix(header))
        # Control-flow blocks remain excluded by the complete transformation.
        text = model.beside_unsafe("int f() { if (true) { } while (false) { } }")
        self.assertEqual(text.count(model.UNRELATED), 1)

    def test_an_unsafe_block_must_not_change_a_verdict(self) -> None:
        text = model.beside_unsafe(
            "import std.vector;\nclass A { public: A(int v) : v(v) {} int get() && { return 1; } };\n"
            "int main() { for (mut int i = 0; i < 2; ++i) { } f{[](int x) -> int { return x; }}; }\n")
        block = " " + model.UNRELATED
        self.assertEqual(text, "import std.vector;\nextern \"C\" { void free(void* p); }\n"
                         f"class A {{ public: A(int v) : v(v) {{{block}}} int get() && {{{block} "
                         f"return 1; }} }};\nint main() {{{block} for (mut int i = 0; i < 2; ++i) "
                         f"{{ }} f{{[](int x) -> int {{{block} return x; }}}}; }}\n")
        verdict = comparison.Verdict
        result = comparison.Result("k", "agree", verdict("reject"), verdict("reject"),
                                   new=verdict("reject"), beside=verdict("accept"),
                                   new_beside=verdict("unsupported"))
        self.assertEqual(comparison.unsafe_blocks([result], comparison.CURRENT),
                         ("0 of 1 judged, 0 not judged", ["k"]))
        self.assertEqual(comparison.unsafe_blocks([result], comparison.NEW),
                         ("0 of 0 judged, 1 not judged", []))
        self.assertIn("changes the verdict of today", comparison.found_now(result))

    def test_reasons_and_rules_are_counted_apart(self) -> None:
        verdict = comparison.Verdict

        def result(route: str, rust: str, new: str, message: str = "") -> comparison.Result:
            key = next(c.key for c in model.cases() if c.route == route)
            return comparison.Result(key, "agree", verdict("accept"), verdict(rust),
                                     new=verdict(new, message=message),
                                     new_outcome=comparison.STRICT)

        self.assertEqual(comparison.unjudged([
            result("kept", "reject", "unsupported", comparison.INCOMPLETE),
            result("kept", "accept", "unsupported", "a closure body"),
            result("kept", "reject", "unsupported", "a closure body"),
            result("kept", "accept", "accept")]),
            [f"  {comparison.INCOMPLETE}: 1 that rustc rejects, 0 that it accepts",
             "  unsupported: 1 that rustc rejects, 1 that it accepts"])
        self.assertEqual(comparison.rejections_by_rule([
            result("kept", "accept", "reject"), result("late_receiver.local", "accept", "reject")],
            comparison.NEW), "1; and 1 against GTI's own rule `"
            + model.find_route("late_receiver.local").difference + "`")

    def test_outcomes(self) -> None:
        verdict = comparison.Verdict
        expected = {
            ("accept", "accept"): "agree", ("reject", "reject"): "agree",
            ("accept", "reject"): "UNSOUND?", ("reject", "accept"): "too strict",
            ("ice", "accept"): "ICE", ("ice", "reject"): "ICE",
            ("other", "accept"): "invalid", ("accept", "other"): "invalid",
            ("ice", "other"): "invalid", ("restricted", "reject"): "restricted",
            ("unsupported", "accept"): "no verdict", ("not judged", "reject"): "no verdict",
            ("accepted, bodies not confirmed", "accept"): "no verdict",
            ("accepted, bodies not confirmed", "reject"): "UNSOUND?"}
        for (gti, rust), outcome in expected.items():
            self.assertEqual(comparison.outcome(verdict(gti), verdict(rust)), outcome)


    def test_a_type_that_may_hold_no_borrow_is_restricted(self) -> None:
        other = "t.gti:1:1: error[GTI-S2003]: Cannot initialize\n"
        for message in ("[GTI-S2018]: Unique allocation cannot retain checked borrowed state because",
                        "[GTI-S2029]: Type 'View' does not satisfy concept 'std::relocatable<View>'."):
            text = f"t.gti:1:1: error{message}\n"
            self.assertEqual(comparison.classify_gti(65, text).kind, "restricted")
        unknown = "t.gti:1:1: error[GTI-S2029]: Type 'View' does not satisfy concept 'std::other<View>'.\n"
        self.assertEqual(comparison.classify_gti(65, unknown).kind, "other")
        self.assertEqual(comparison.classify_gti(65, text + other).kind, "other")

    def test_the_coverage_names_borrows_and_ignores_other_values(self) -> None:
        from debug import borrow_coverage as coverage
        names = {"operand": ["Value", "Constant"], "root": ["Binding", "Symbol"], "projection": ["Field"],
                 "loan": ["Local", "Stored"], "terminator": ["None", "Return"], "instruction": []}
        held, plain = "traits(0,0,1,1,1,1,1,1,1,2)", "traits(0,0,1,1,1,1,0,1,1,2)"
        text = ("body kind=3 owner=7 x\n"
                f"  p1 a=0 root=0 b=0 projections=[projection(0;field=2)] type=t {held}\n"
                f"  p2 a=0 root=1 b=0 projections=[] type=t {plain}\n"
                f"  %1 info {held}\n  %2 info {plain}\n"
                "  loan1 kind=1 parent=loan0 source=p1 access=1 escapes=1\n"
                "    i1 assign result=- destination=1 loan=- operation=none "
                "operands=[operand(0;value=1;place=0;loan=0;x)]\n"
                "    i2 load result=2 destination=2 loan=- operation=none "
                "operands=[operand(0;value=2;place=0;loan=0;x)]\n"
                "    term 1 value=operand(0;value=1;place=0;loan=0;x)\n")
        body, = coverage.bodies(text, names)
        self.assertEqual(coverage.forms_of(body, names), {
            "loan: Stored mut of Binding.Field escapes", "instruction: assign",
            "operand: assign Value", "destination: assign Binding.Field",
            "terminator: Return with Value"})
        self.assertEqual(len(coverage.bodies(text, names, {(3, 7): "f"})), 1)
        self.assertEqual(coverage.bodies(text, names, {(3, 8): "f"}), [])

    def test_the_coverage_counts_only_the_programs_own_bodies(self) -> None:
        from debug import borrow_coverage as coverage
        source = "class Own {\n  int part() { return 1; }\n};\nint main() { return std::size(1); }\n"
        report = "".join(f"region-check body {name} [3 {i}]: accepted a=1\n" for i, name in enumerate(
            ("main", "Own::part", "vector::push_back", "size")))
        self.assertEqual(coverage.written_in(source, report), {(3, 0): "main", (3, 1): "Own::part"})

    def test_inheritance_may_not_change_a_verdict(self) -> None:
        def differences(kind: str, flat: str, key: str = "k", rust: str = "accept") -> int:
            result = comparison.Result(key, "", comparison.Verdict(kind), comparison.Verdict(rust))
            result.flat = comparison.Verdict(flat)
            return len(comparison.flat_differences([result]))
        self.assertEqual(differences("accept", "reject"), 1)
        self.assertEqual(differences("reject", "accept"), 1)
        self.assertEqual(differences("reject", "reject"), 0)
        self.assertEqual(differences("ice", "accept"), 1)
        self.assertEqual(differences("reject", "ice"), 1)
        self.assertEqual(differences("ice", "ice"), 0)
        self.assertEqual(differences("unsupported", "accept"), 0)
        # Nothing else would report these, since the program with inheritance has no verdict.
        self.assertEqual(differences("unsupported", "accept", rust="reject"), 1)
        for listed in {key for _, key in comparison.CRASHES_IN_ONE_FORM}:
            self.assertEqual(differences("ice", "accept", listed, "reject"), 1)
        # Both forms accept it, so the program with inheritance is reported already.
        self.assertEqual(differences("accept", "accept", rust="reject"), 0)
        for _, listed in comparison.CRASHES_IN_ONE_FORM:
            model.parse_key(listed)
            self.assertEqual(differences("ice", "accept", listed), 0)
            self.assertEqual(differences("accept", "reject", listed), 1)
            # A listed crash that is gone has to leave the list.
            self.assertEqual(differences("accept", "accept", listed), 1)
        for case in model.shape_cases():
            if model.shape_of(case) in ("base_field", "virtual_store"):
                route = model.find_route(case.route)
                program = model.render(case, route=route.flat).gti
                self.assertNotIn(" : public", program)
                self.assertNotIn("interface", program)
                self.assertNotIn("override", program)
                self.assertEqual(program.partition("int main()")[2],
                                 model.render(case).gti.partition("int main()")[2])

    def test_a_decided_difference_is_counted_and_has_to_exist(self) -> None:
        key = "int/class/late_receiver.local/once/none/value"

        def differences(rust: str, direct: str, of: str = key) -> tuple[list[str], list[str]]:
            result = comparison.Result(of, comparison.AGREE, comparison.Verdict("accept"),
                                       comparison.Verdict(rust))
            result.direct = comparison.Verdict(direct, ["E0499"])
            return comparison.named_differences([result])
        lines, failures = differences("accept", "reject")
        self.assertIn("late_receiver.local: 1 of 1, E0499; today's checker accepts 1", lines[0])
        self.assertEqual(failures, [])
        self.assertEqual(differences("reject", "reject")[1], [])
        self.assertEqual(len(differences("accept", "accept")[1]), 1)
        # The Rust text of the route is stricter than the same words: it says something else.
        self.assertEqual(len(differences("reject", "accept")[1]), 1)
        self.assertGreater(len(differences("accept", "other")[1]), 0)
        # A route that is wrong in itself has a rule stricter than Rust's.
        stricter = "int/class/task_borrow.typed_reads_outside_moved_wrong/once/none/value"
        self.assertEqual(differences("reject", "accept", stricter)[1], [])
        # One that both languages refuse shows no difference, and is no fault either.
        both = "int/class/elided_result.function_text_unwritten/once/none/value"
        self.assertEqual(differences("reject", "reject", both)[1], [])
        self.assertEqual(len(differences("reject", "accept", both)[1]), 1)
        for verdicts in (("reject", "reject"), ("accept", "accept"), ("accept", "reject")):
            self.assertGreater(len(differences(*verdicts, stricter)[1]), 0)
        for case in model.shape_cases():
            route = model.find_route(case.route)
            self.assertEqual(bool(route.direct), bool(route.difference), case.route)

    def test_a_long_run_says_at_once_what_is_wrong(self) -> None:
        def result(kind: str, fault: str = "") -> comparison.Result:
            return comparison.Result("k", kind, comparison.Verdict("accept"),
                                     comparison.Verdict("reject"), second_fault=fault)
        with tempfile.TemporaryDirectory() as directory:
            file, output = Path(directory) / "all.json", io.StringIO()
            with contextlib.redirect_stdout(output):
                progress = comparison.Progress(3, str(file))
                for each in (result(comparison.AGREE), result(comparison.UNSOUND),
                             result(comparison.AGREE, "two")):
                    progress(each)
            self.assertEqual(output.getvalue().count("found: "), 2)
            self.assertEqual(len(Path(f"{file}l").read_text().splitlines()), 3)

    def test_no_acceptance_is_reported_without_what_was_judged(self) -> None:
        def text(*verdicts: str) -> str:
            reject = comparison.Verdict("reject")
            return comparison.acceptances(
                [comparison.Result("k", "", comparison.Verdict(v), reject) for v in verdicts],
                comparison.CURRENT)
        self.assertEqual(text("reject", "accept"), "1 of 2 judged")
        self.assertEqual(text("reject", "ice", "not reached"), "0 of 1 judged, 2 not judged")
        self.assertEqual(text("ice", "not reached"), "JUDGED NONE of 2")

    def test_a_program_refused_before_the_check_is_not_reached(self) -> None:
        def kind(line: str, status: int = 1, error: str = "p.gti:3:4: error[GTI-S2017]: Ambiguous.\n") -> str:
            output = f"region-check NOT JUDGED: refused today: {line}\n{error}"
            return comparison.judge_new(status, output, SOURCE, MIR)[0].kind
        for line in ("Ambiguous.", "Ambiguous. GTI-S2017 at p.gti:3; Name it.; p.gti:3: Here."):
            self.assertEqual(kind(line), comparison.NOT_REACHED)
            self.assertEqual(kind(line, 0, ""), comparison.UNCHECKED)
        self.assertEqual(kind("Something else. GTI-S2017 at p.gti:3"), comparison.UNCHECKED)
        self.assertEqual(kind("Ambiguous. GTI-S2045 at p.gti:3"), comparison.UNCHECKED)

    def test_the_new_checker_is_judged_by_its_own_report(self) -> None:
        def kind(output: str, status: int = 0, mir: str | None = MIR) -> str:
            return comparison.judge_new(status, output, SOURCE, mir)[0].kind
        today = "t.gti:1:1: error[GTI-S2017]: x\n"
        self.assertEqual(kind(report() + today, 65), "accept")
        self.assertEqual(kind(report() + today, 65, None), "accepted, bodies not confirmed")
        self.assertEqual(kind(today, 65), "not judged")
        self.assertEqual(kind(report() + "t.gti:1:1: error[GTI-B0001]: x\n", 65), "ice")
        self.assertEqual(kind(report((("helper", "accepted"), ("main", "rejected")))), "reject")

    def test_the_enforced_verdict_is_that_of_the_compilation(self) -> None:
        def error(code: str, text: str = "x") -> str:
            return f"t.gti:1:1: error[GTI-{code}]: {text}\n"
        restricted = "Unique allocation cannot retain checked borrowed state because of this."
        for status, output, kind in (
                (0, "", comparison.ACCEPT), (65, error("S2017"), REJECT), (65, error("S2045") + error("S2127"), REJECT),
                (65, error("S2085"), REJECT), (65, error("S2141"), REJECT), (65, error("S2145"), comparison.UNSUPPORTED),
                # A borrow error stands, whatever else has no proof.
                (65, error("S2145") + error("S2017"), REJECT),
                (65, error("S2017") + error("B0001"), comparison.ICE), (65, error("S2003"), comparison.OTHER),
                (65, error("S2003") + error("S2017"), comparison.OTHER), (65, error("S2018", restricted), comparison.RESTRICTED),
                (65, error("S2045", "Values carrying stored references cannot have global or static storage duration."), comparison.RESTRICTED),
                (1, error("S2017"), comparison.ICE), (0, error("S2017"), comparison.ICE), (65, "", comparison.ICE),
                (-11, error("S2017"), comparison.CRASHED), (139, "", comparison.CRASHED), (-1, "stopped", comparison.OVER_LIMIT)):
            found = comparison.classify_enforced(status, output)
            self.assertEqual((found.kind, found.enforced), (kind, True), (status, output))
        # No proof is never agreement, on either side.
        for rust in (comparison.ACCEPT, REJECT):
            self.assertEqual(comparison.outcome(comparison.classify_enforced(65, error("S2145")), Verdict(rust)), comparison.NO_VERDICT)

    def test_an_enforced_verdict_has_to_agree_with_its_report(self) -> None:
        def judged(status: int, output: str, reported: str, again: int | None = None) -> Verdict:
            return comparison.judge_enforced(status, output, (status if again is None else again, reported + output), SOURCE, None if status else MIR)
        fault = "t.gti:1:1: error[GTI-S2017]: x\n"
        wrong = report((("helper", "accepted"), ("main", "rejected")))
        self.assertEqual(judged(0, "", report()).contradiction, "")
        found = judged(65, fault, wrong)
        self.assertEqual((found.kind, found.functions, found.contradiction), (REJECT, ["main"], ""))
        self.assertIn("reject", judged(0, "", wrong).contradiction)
        self.assertIn("not judged", judged(0, "", "").contradiction)
        self.assertIn("accept", judged(65, fault, report()).contradiction)
        self.assertIn("ice", judged(65, fault, wrong, 70).contradiction)

    def test_an_error_before_any_body_is_judged_names_its_function(self) -> None:
        source = ("class Num {\npublic:\n  Num() {}\n  ~Num() { int k = 1; }\n  bool operator==(Num& o) { return true; }\n};\n"
                  "async Num<a> pick<lifetime a>(int&<a> n) { if (n > 1) { return n; } return n; }\nint total = pick(1);\nint main() { return 0; }\n")
        for line, column, name in ((3, 11, "Num::new"), (4, 13, "Num::drop"), (5, 30, "Num::operator=="), (7, 62, "pick"), (7, 75, "pick"),
                                   (8, 13, "module"), (9, 14, "main")):
            self.assertEqual(comparison.functions_at(source, f"t.gti:{line}:{column}: error[GTI-S2045]: x\n"), [name])
        rust = "static A: i32 = 1;\nthread_local! { static B: i32 = f(); }\nfn main() {}\n"
        self.assertEqual([name for _, name in comparison.rust_functions(rust)], ["module", "module", "main"])

    def test_a_program_with_threads_gets_its_profile(self) -> None:
        case = model.Case("int", "class", "workers.two_read", "once", "none", "value")
        self.assertEqual(model.profile(model.render(case).gti), ["--execution-profile", "concurrent"])
        self.assertEqual(model.profile(model.render(replace(case, route="hashed.protocol_moved")).gti), [])

    def test_a_wrong_function_that_is_accepted_beside_an_unsupported_body_is_found(self) -> None:
        def result(blamed: list[str], *bodies: tuple[str, str], functions: tuple[str, ...] = ()) -> comparison.Result:
            new = comparison.judge_new(0, report(bodies), "", None)[0]
            return comparison.Result("k", "", new, comparison.Verdict(
                "reject", blamed=blamed, functions=list(functions)), new=new)
        half = ("put", "unsupported"), ("main", "accepted")
        self.assertTrue(result(["x"], *half).accepted_wrong)
        self.assertIn("accepts `main`", comparison.found_now(result(["x"], *half)))
        # The function that rustc blames counts, not only `main`.
        other = [comparison.FUNCTION]
        def said(rust: str, *bodies: tuple[str, str]) -> str:
            found = result(other, *bodies, functions=(rust,))
            return next(how for how in (comparison.ACCEPTED, comparison.AMBIGUOUS, comparison.NO_BODY, comparison.UNJUDGED)
                        if found.blamed_as(how) == [rust])
        main = ("main", "unsupported")
        self.assertEqual(said("A::put", ("A::put", "accepted"), main), "accepted")
        self.assertEqual(said("put", ("put", "unsupported"), ("main", "accepted")), "unjudged")
        # Two classes with one method name: the class decides, and without it the answer is open.
        two = ("A::put", "accepted"), ("B::put", "unsupported"), main
        self.assertEqual(said("A::put", *two), "accepted")
        self.assertEqual(said("B::put", *two), "unjudged")
        self.assertEqual(said("put", *two), "ambiguous")
        self.assertEqual(said("C::put", *two), "ambiguous")
        self.assertEqual(said("C::put", ("B::put", "unsupported"), main), "unjudged")
        self.assertEqual(said("gone", *two), "without a body")
        # Two constructors, two destructors, and two instances of one function.
        made = ("A::constructor", "accepted"), ("B::constructor", "unsupported"), ("B::destructor", "accepted"), main
        self.assertEqual(said("A::new", *made), "accepted")
        self.assertEqual(said("B::new", *made), "unjudged")
        self.assertEqual(said("B::drop", *made), "accepted")
        self.assertEqual(said("put", ("put", "unsupported"), ("put", "accepted"), main), "accepted")
        self.assertIn("another class", comparison.found_now(result(other, *two, functions=("put",))))
        blamed_caller = result(other, ("A::put", "accepted"), ("main", "rejected"), functions=("A::put",))
        self.assertTrue(blamed_caller.rejected_elsewhere)
        self.assertFalse(blamed_caller.accepted_wrong)
        for rust, elsewhere in (("A::put", False), ("put", False), ("B::put", True)):
            self.assertEqual(result(other, ("A::put", "rejected"), ("main", "rejected"),
                                    functions=(rust,)).rejected_elsewhere, elsewhere)
        # An agreed place holds for its own pairs and for exactly these functions.
        for place, elsewhere in ((("main", "destroyed"), False), (("helper", "destroyed"), True)):
            moved = result(other, (place[0], "rejected"), functions=("Loud::consumed",))
            self.assertTrue(moved.rejected_elsewhere)
            moved.key = "int/class/consumed.base_field_mut_moved/once/none/value"
            self.assertEqual(moved.rejected_elsewhere, elsewhere)
        # A record that does not name the other function says nothing about `main`.
        self.assertFalse(result([comparison.FUNCTION, "x"], *half).accepted_wrong)
        self.assertFalse(result(["x"], ("put", "accepted"), ("main", "unsupported")).accepted_wrong)

    def test_an_accepted_function_beside_an_internal_error_is_found(self) -> None:
        text = report((("put", "accepted"), ("main", "unsupported"))).replace("region-check ", "beside-error ")
        self.assertEqual(comparison.judge_beside_error(text), Verdict("unsupported", accepted=["put"], unjudged=["main"]))
        self.assertEqual(comparison.judge_beside_error("beside-error NO MIR"), Verdict("no MIR"))
        new = Verdict(comparison.ICE, beside_error="unsupported", accepted=["put"], unjudged=["main"])
        self.assertEqual(comparison.Result("k", "", new, Verdict(REJECT, functions=["put"]), new=new).accepted_wrong, ["put"])

    def test_a_compiler_that_is_killed_fails_the_run(self) -> None:
        def crashes(today: str, new: str) -> int:
            return len(comparison.crashes(comparison.Result("k", today, Verdict(""), Verdict(REJECT), new=Verdict(""),
                                                            new_outcome=new)))
        self.assertEqual(crashes(comparison.CRASHED, comparison.AGREE), 1)
        self.assertEqual(crashes(comparison.AGREE, comparison.CRASHED), 1)
        self.assertEqual(crashes(comparison.CRASHED, comparison.CRASHED), 2)
        self.assertEqual(crashes(comparison.AGREE, comparison.CRASH), 1)
        # The reviewed list has the internal errors of today's compiler, which both have.
        self.assertEqual(crashes(comparison.CRASH, comparison.CRASH), 0)
        # What both take too long for is the compiler's, and listed. The new checker alone fails.
        self.assertEqual(crashes(comparison.OVER_LIMIT, comparison.OVER_LIMIT), 0)
        self.assertEqual(crashes(comparison.AGREE, comparison.OVER_LIMIT), 1)
        self.assertEqual(crashes(comparison.CRASH, comparison.OVER_LIMIT), 1)
        self.assertEqual(crashes(comparison.OVER_LIMIT, comparison.AGREE), 0)

    def test_a_rejection_at_another_place_proves_nothing_for_its_shape(self) -> None:
        def pair(rust: str, new: str, *functions: str) -> comparison.Result:
            return comparison.Result("int/class/push/once/none/value", "", Verdict(rust), Verdict(rust, functions=["f"]),
                                     new=Verdict(new, functions=list(functions)))
        shape = comparison.shape_of(model.parse_key("int/class/push/once/none/value"))
        for results, wrong, right in (([pair(REJECT, REJECT, "f")], False, False), ([pair(REJECT, REJECT, "g")], True, False),
                                      ([pair(REJECT, "unsupported")], True, False), ([pair("accept", "accept")], False, False),
                                      ([pair("accept", REJECT)], False, True)):
            found = comparison.unproven(results)
            self.assertEqual((shape in found[REJECT], shape in found["accept"]), (wrong, right))
        self.assertTrue(any(shape in line for line in comparison.check_proof([pair(REJECT, REJECT, "g")])))
        self.assertTrue(any("stale" in line for line in comparison.check_proof([])))
        self.assertEqual([comparison.judged_by_shape([pair(REJECT, REJECT, name)])[shape] for name in "fg"], [[1, 1, 0, 0], [0, 1, 0, 0]])

    def test_a_new_wrong_pair_without_a_verdict_fails(self) -> None:
        def pair(new: str, rust: str = REJECT, **more) -> comparison.Result:
            return comparison.Result("int/class/push/once/none/value", "", Verdict(rust), Verdict(rust),
                                     new=Verdict(new, message="refused today: GTI-S2018 at a.gti:1", **more))
        shape = comparison.shape_of(model.parse_key("int/class/push/once/none/value"))
        silent, unsupported = pair(comparison.NOT_REACHED), pair("unsupported")
        nothing = {"nothing behind GTI-S2018": 1}
        self.assertEqual(comparison.check_without_verdict([silent], {shape: nothing}), [])
        self.assertTrue(any("1 more" in line for line in comparison.check_without_verdict([silent], {})))
        self.assertTrue(any("1 more" in line for line in comparison.check_without_verdict([unsupported], {})))
        self.assertTrue(any("stale" in line for line in comparison.check_without_verdict([], {shape: nothing})))
        # A verdict behind the stop counts, and so does nothing about a right pair.
        for judged in (pair(comparison.NOT_REACHED, behind_refusal=REJECT), pair("accept"), pair(comparison.NOT_REACHED, "accept")):
            self.assertEqual(comparison.without_verdict([judged]), {})

    def test_a_rejection_behind_a_stop_has_a_place_too(self) -> None:
        def behind(*functions: str, rust: tuple[str, ...] = ("f",)) -> str:
            text = report([(name, "rejected") for name in functions]).replace("region-check ", "past-refusal ")
            said = comparison.judge_beside_error(text, "past-refusal ")
            self.assertEqual((said.kind, said.functions), (REJECT, sorted(functions)))
            return comparison.Result("k", "", Verdict(REJECT), Verdict(REJECT, functions=list(rust)), new=Verdict(
                comparison.NOT_REACHED, behind_refusal=said.kind, behind_functions=said.functions)).behind_place
        self.assertEqual([behind("f"), behind("f", "g"), behind("g"), behind("f", rust=())],
                         [comparison.AT_FAULT, comparison.AT_FAULT, comparison.IN_ANOTHER, comparison.NO_PLACE])

    def test_what_is_left_out_is_printed(self) -> None:
        def pair(key: str, rust: str, new: str, **more) -> comparison.Result:
            kinds = {(REJECT, REJECT): "agree", ("accept", REJECT): comparison.STRICT}
            return comparison.Result(key, "agree", Verdict(rust), Verdict(rust, functions=["main"]), runs={}, new=Verdict(new, **more),
                                     new_outcome=kinds.get((rust, new), ""))
        late, plain = "int/class/late_reader.local/once/none/value", "int/class/push/once/none/value"
        def said(*results: comparison.Result) -> str:
            return "\n".join(comparison.left_out(list(results), [comparison.CURRENT, comparison.NEW]))
        self.assertIn("on the list, right, and rejected, */late_reader.*: By LC-5", said(pair(late, "accept", REJECT)))
        self.assertIn("rejected behind a stop in another function", said(pair(
            plain, REJECT, comparison.NOT_REACHED, behind_refusal=REJECT, behind_functions=["g"])))
        self.assertIn("nothing shows what", said(pair(plain, REJECT, comparison.NOT_REACHED)))
        self.assertIn("one of them does not say where", said(pair(plain, REJECT, REJECT)))
        self.assertNotIn("does not say where", said(pair(plain, REJECT, REJECT, functions=["main"])))


class MemoryCheckTest(unittest.TestCase):
    """What the check writes into a program. Whether it then sees a fault is measured by
    the raw twins of every comparison."""

    def watch(self, body: str) -> str:
        return memory_check.watch(f"import std.vector;\nint main() {{\n{body}\n}}\n", ["o"])

    def test_the_end_of_a_block_and_a_move(self) -> None:
        text = self.watch("  { mut int o = 1; }")
        self.assertIn("mut WatchedScope<int> scope_1{1}; mut int o = 1; scope_1.at = &o;", text)
        text = self.watch("  mut Box o{};\n  take(std::move(o));")
        self.assertIn("take(std::move(o)); scope_1.end();", text)
        # An assignment gives the storage a value again.
        text = self.watch("  mut Box o{};\n  take(std::move(o));\n  o = Box();")
        self.assertNotIn("scope_1.end();", text)
        self.assertNotIn("WatchedScope", self.watch("  int other = 1;"))

    def test_a_field_is_no_variable(self) -> None:
        for kind in ("class In", "struct In<lifetime a>", "export class In : public Base<void(int)>"):
            text = memory_check.watch(f"import std.vector;\n{kind} {{\n  mut int o = 1;\n"
                                      "  void set() mut {{ mut int o = 2; }}\n};\n", ["o"])
            self.assertIn("{\n  mut int o = 1;\n", text)
            self.assertIn("scope_1{1}; mut int o = 2; scope_1.at = &o;", text)

    def test_a_parameter_ends_when_its_function_returns(self) -> None:
        text = memory_check.watch("import std.vector;\nconst Box* keep(Box o) { return &o; }\n", ["o"])
        self.assertIn("(Box o) { mut WatchedArgument<Box> scope_1{}; scope_1.at = &o; return &o; }", text)
        ir = ("define void @made() {\nentry:\n  call void @gti_argument_begin()\n  ret void\n}\n"
              "define i1 @keep(ptr %0) {\nentry:\n  call void @made()\n  br i1 %1, label %a, label %b\n\n"
              "a:\n  ret i1 true\n\nb:\n  ret i1 false\n}\n"
              "define i1 @main() {\nentry:\n  %1 = alloca i32, align 4\n  %11 = alloca i32, align 4\n"
              "  store i32 1, ptr %1, align 4\n  store i32 1, ptr %11, align 4\n"
              "  %2 = call i1 @keep(ptr %1)\n  ret i1 %2\n}\n")
        marked = memory_check.mark_calls(ir)
        made, keep, main = re.findall(r"^define .*?^}$", marked, re.M | re.S)
        self.assertNotIn("gti_call", made)
        self.assertIn("entry:\n  call void @gti_call_begin()\n", keep)
        self.assertEqual(keep.count("  call void @gti_call_end()\n  ret i1 "), 2)
        # The caller makes the argument by the name of its storage. No other storage is one.
        self.assertIn("call void @gti_argument_made(ptr %1)\n  store i32 1, ptr %1,", main)
        self.assertNotIn("made(ptr %11)", main)
        self.assertNotIn("gti_call", main)
        plain = ir.replace("gti_argument_begin", "other")
        self.assertEqual(memory_check.mark_calls(plain), plain)

    def finding(self, status: int, right: int | None) -> memory_check.Finding:
        def invoke(command: list[str], work: Path) -> tuple[int, str]:
            if "--emit-llvm" in command:
                (work / "x.ll").write_text("", encoding="utf-8")
            return (status, "") if command[0] == "/usr/bin/env" else (0, "")
        with tempfile.TemporaryDirectory() as folder:
            Path(folder, "libgti_runtime.a").touch()
            check = memory_check.MemoryCheck(str(Path(folder, "gti")), "clang", Path(folder), invoke)
            return check.run("x", "int main() { return 0; }\n", ["o"], right)

    def test_the_right_status_need_not_be_zero(self) -> None:
        for status, right, kind in ((0, 0, memory_check.CLEAN), (3, 3, memory_check.CLEAN),
                                    (3, 0, memory_check.WRONG_VALUE), (0, 3, memory_check.WRONG_VALUE),
                                    (-11, 3, memory_check.WRONG_VALUE), (3, None, memory_check.WRONG_VALUE)):
            self.assertEqual(self.finding(status, right).kind, kind, (status, right))

    def test_the_right_status_is_that_of_the_rust_program(self) -> None:
        case = model.parse_key("string/class/push/once/none/value")
        wrong = replace(case, event="write")
        digest = lambda one: comparison.digest(model.render(one).rust)
        def right(one, verdicts: dict) -> int | None:
            return comparison.right_status(one, comparison.Tools("", "recorded", Path(), recorded=verdicts))
        accepted = comparison.Verdict(comparison.ACCEPT, status=3)
        self.assertEqual(right(case, {digest(case): accepted}), 3)
        # An old record says nothing of it, and that is not 0.
        self.assertIsNone(right(case, {digest(case): comparison.Verdict(comparison.ACCEPT)}))
        rejected = comparison.Verdict(REJECT)
        self.assertEqual(right(wrong, {digest(wrong): rejected, digest(case): accepted}), 3)
        self.assertEqual(right(wrong, {digest(wrong): rejected}), 0)

    def test_every_rust_program_is_built_in_its_own_directory(self) -> None:
        # rustc writes its object files under the name of the crate, which all of them share.
        built, ran = [], []
        def invoke(command: list[str], work: Path, seconds: int = 0) -> tuple[int, str]:
            if command[0] != "rustc":
                ran.append(command[0])
                return 3, ""
            if "-o" in command:
                built.append(work)
            return 0, ""
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(comparison, "invoke", invoke):
            tools = comparison.Tools("", "rustc", Path(folder))
            for name in ("one", "two"):
                self.assertEqual(comparison.rust_status(name, f"fn main() {{}} // {name}", tools), 3)
        self.assertEqual(len(set(built)), 2)
        self.assertEqual([Path(one).parent for one in ran], built)

    def test_a_listed_exit_names_a_pair_that_the_model_makes(self) -> None:
        keys = [case.key for case in model.cases()]
        for one in comparison.listed_exits():
            matching = [key for key in keys if comparison.fnmatchcase(key, one["match"])]
            self.assertTrue(matching, one["match"])
            self.assertEqual(comparison.right_status(model.parse_key(matching[0]), None), one["status"])

    def test_a_reported_access_and_a_wrong_result_are_faults(self) -> None:
        for kind in (memory_check.BAD_ACCESS, memory_check.WRONG_VALUE):
            self.assertTrue(comparison.wrong(memory_check.Finding(kind)))
        for kind in (memory_check.CLEAN, memory_check.NOT_RUN):
            self.assertFalse(comparison.wrong(memory_check.Finding(kind)))


class ReviewedListTest(unittest.TestCase):
    """A shape with one kind of program, or a fault nobody sees, needs a reason."""

    def result(self, key: str, gti: str, rust: str, twin: str = "") -> comparison.Result:
        gti, rust = comparison.Verdict(gti), comparison.Verdict(rust)
        return comparison.Result(key, comparison.outcome(gti, rust), gti, rust,
                                 twin=memory_check.Finding(twin) if twin else None)

    def failures(self, check, constant: str, entries: list[dict], *arguments) -> list[str]:
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder, "list.json")
            path.write_text(json.dumps(entries), encoding="utf-8")
            with mock.patch.object(comparison, constant, path):
                return check(*arguments)

    KEYS = ("int/class/mut_reference.local/once/none/value",
            "int/class/mut_reference.local/once/write/value")

    def test_one_kind_only(self) -> None:
        def kinds(gti: str, rust: str, entries=()) -> list[str]:
            results = [self.result(self.KEYS[0], "accept", "accept"),
                       self.result(self.KEYS[1], gti, rust)]
            return self.failures(comparison.check_kinds, "ONE_SIDED", list(entries), results,
                                 [comparison.CURRENT], True)
        self.assertEqual(kinds("reject", "reject"), [])
        self.assertTrue(any("mut_reference: no program that rustc reject" in failure
                            for failure in kinds("accept", "accept")))
        # Rust has both kinds and GTI accepts everything.
        self.assertTrue(any("today's checker and rustc both reject" in failure
                            for failure in kinds("accept", "reject")))
        entry = {"where": "mut_reference", "checker": comparison.CURRENT, "missing": "reject",
                 "reason": "why"}
        self.assertEqual(len(kinds("accept", "reject")) - 1,
                         len(kinds("accept", "reject", [entry])))
        self.assertTrue(any("stale" in failure for failure in kinds("reject", "reject", [entry])))
        with self.assertRaises(ValueError):
            kinds("reject", "reject", [{**entry, "reason": " "}])

    def test_open_work_is_counted(self) -> None:
        entry = {"where": "mut_reference", "checker": comparison.CURRENT, "missing": "reject", "reason": "why",
                 "open": "an async body"}
        results = [self.result(self.KEYS[0], "accept", "accept"), self.result(self.KEYS[1], "accept", "reject")]
        with contextlib.redirect_stdout(io.StringIO()) as printed:
            self.failures(comparison.check_kinds, "ONE_SIDED", [entry], results, [comparison.CURRENT], True)
        self.assertIn("1 places have only one kind", printed.getvalue())
        self.assertIn("1 an async body", printed.getvalue())

    def test_a_partner_is_the_wrong_program_of_a_right_route(self) -> None:
        from debug import rust_borrow_shapes as shapes
        for shape, patterns in shapes.PARTNERS.items():
            routes = [name for name in shapes.VARIANTS if name.startswith(shape + ".")]
            found = {name: other for name in routes if (other := shapes.partner(name))}
            self.assertNotIn(None, found.values())
            self.assertFalse([name for name, other in found.items() if name == other or other in found], shape)
            for pattern, wrong in patterns:
                with self.subTest(shape=shape, pattern=pattern):
                    names = [name.split(".", 1)[1] for name in found]
                    self.assertTrue([n for n in names if (m := re.fullmatch(pattern, n))
                                     and found[f"{shape}.{n}"] == f"{shape}.{m.expand(wrong)}"])
        # A wrong route has no partner: nothing may stand in for a right program.
        self.assertEqual([name for name, route in shapes.VARIANTS.items() if route.never and shapes.partner(name)], [])

    def test_a_partner_counts_only_once_rustc_rejects_it(self) -> None:
        right, wrong = ("int/class/from_receiver.receiver_changes/once/none/value", "int/class/from_receiver.field_changed/once/write_after_use/value")
        def missing(kind: str) -> bool:
            results = [self.result(right, "accept", "accept"), self.result(wrong, kind, kind)]
            return ("route from_receiver.receiver_changes", "reject") in comparison.one_sided(results, "rustc")
        self.assertFalse(missing("reject"))
        self.assertTrue(missing("accept"))

    def test_a_missed_fault(self) -> None:
        def missed(twin: str, entries=()) -> list[str]:
            return self.failures(comparison.check_undetected, "UNDETECTED", list(entries),
                                 [self.result(self.KEYS[1], "reject", "reject", twin)], True)
        entry = {"routes": ["mut_reference.local"], "events": ["write"], "reason": "why"}
        self.assertEqual(missed("bad access"), [])
        self.assertEqual(len(missed("clean")), 1)
        self.assertEqual(missed("clean", [entry]), [])
        self.assertEqual(len(missed("clean", [{**entry, "events": ["move"]}])), 2)
        self.assertEqual(len(missed("bad access", [entry])), 1)
        # Each name has to be needed.
        wide = {**entry, "routes": ["mut_reference.local", "mut_reference.reborrow"]}
        self.assertEqual(len(missed("clean", [wide])), 1)

    def test_the_recorded_lists_are_valid(self) -> None:
        cases = list(model.cases())
        for entry in json.loads(comparison.UNDETECTED.read_text(encoding="utf-8")):
            self.assertTrue(entry["reason"].strip())
            self.assertLessEqual(set(entry["events"]), set(model.SHAPE_EVENTS))
            for name in entry["routes"]:
                events = {c.event for c in cases if comparison.fnmatchcase(c.route, name)}
                self.assertTrue(events & set(entry["events"]), f"{name} matches no case")
        entries = comparison.load_one_sided(comparison.ONE_SIDED)
        self.assertEqual(len(entries), len({(e.where, e.checker, e.missing) for e in entries}))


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
        self.assertEqual(comparison.classify_gti(status, output).kind, comparison.OVER_LIMIT)
        self.assertEqual(comparison.classify_rust(status, output).kind, comparison.OTHER)

    def test_time(self) -> None:
        self.limit("TIMEOUT_SECONDS", 1)
        status, output = self.outcome("import time; time.sleep(60)")
        self.assertEqual((status, output), (-1, "stopped after 1 s"))

    def test_nothing_starts_while_the_pause_file_exists(self) -> None:
        self.limit("PAUSE_SECONDS", 0.01)
        with tempfile.TemporaryDirectory() as folder:
            pause = Path(folder) / "quiet"
            pause.touch()
            waits = []

            def sleep(_: float) -> None:
                waits.append(pause.exists())
                pause.unlink()

            with mock.patch.dict(os.environ, {"GTI_SWEEP_PAUSE": str(pause)}), \
                    mock.patch.object(comparison.time, "sleep", sleep):
                comparison.wait_while_paused()
            self.assertEqual(waits, [True])

    def test_a_crash_after_a_diagnostic_is_no_rejection(self) -> None:
        output = "error[GTI-S2017]: no\n"
        self.assertEqual(comparison.classify_gti(1, output).kind, comparison.REJECT)
        for status in (-6, 134):
            self.assertEqual(comparison.classify_gti(status, output).kind, comparison.CRASHED)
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
                                  comparison.Tools(compiler, rustc, self.root))

    def test_unsound_program_is_run(self) -> None:
        result = self.compare(self.builds, self.rust_reject)
        self.assertEqual(result.outcome, "UNSOUND?")
        self.assertEqual(result.runs, {"-O0": 3, "-O3": 3})
        self.assertTrue(result.misbehaves)

    def test_a_failed_build_hides_no_accepted_program(self) -> None:
        for later, expected in (("echo 'undefined symbols: _trigger' >&2; exit 1", "UNSOUND?"),
                                ("echo 't.gti:1:1: error[GTI-B0001]: x' >&2; exit 70", "ICE"), ("kill -6 $$", "crash")):
            compiler = self.script("later", f'case "$*" in *--emit-mir*) exit 0;; esac\n{later}')
            result = self.compare(compiler, self.rust_reject)
            self.assertEqual((result.outcome, result.runs), (expected, {}))

    def test_a_missing_relation_is_not_an_unsafe_program(self) -> None:
        source = "fn keep() {\n  store();\n}\nfn main() {\n  let o = 1;\n}\n"
        lifetime = "error: lifetime may not live long enough\n --> p.rs:2:3\n"
        dies = "error[E0597]: `{}` does not live long enough\n  --> p.rs:5:3\n"
        missing = comparison.classify_rust(1, lifetime, source)
        self.assertTrue(missing.relation)
        accept, reject = comparison.Verdict(comparison.ACCEPT), comparison.Verdict(comparison.REJECT)
        self.assertEqual(comparison.outcome(accept, missing), comparison.RELATION)
        self.assertEqual(comparison.outcome(reject, missing), comparison.NO_RELATION)
        # A caller that is wrong, or a function that is wrong in itself, is unsafe.
        for output in (dies.format("o"), lifetime + dies.format("o"),
                       dies.format("local").replace(":5:", ":2:")):
            verdict = comparison.classify_rust(1, output, source)
            self.assertFalse(verdict.relation, output)
            self.assertEqual(comparison.outcome(accept, verdict), comparison.UNSOUND)
        self.assertEqual(
            comparison.classify_rust(1, dies.format("o") + dies.format("p"), source).blamed,
            ["o", "p"])

    def test_the_function_of_an_error_is_that_of_its_own_place(self) -> None:
        source = ("struct A;\nimpl A { fn one() {} fn two() { body } }\nfn main() {\n  ends\n}\n")
        output = ("error[E0597]: `a` does not live long enough\n --> p.rs:2:36\n  |\n"
                  "note: requirement from here\n --> p.rs:4:3\n")
        self.assertEqual(comparison.classify_rust(1, output, source).functions, ["A::two"])
        self.assertEqual(comparison.classify_rust(1, output, "struct A;\nasync fn main_task() {      { body } }\n").functions, ["main"])
        self.assertEqual(comparison.classify_rust(1, output.replace("2:36", "2:18"), source).functions, ["A::one"])

    def test_a_function_has_the_name_of_its_class(self) -> None:
        source = ("impl<'a> std::ops::AddAssign<H<'a>> for Bag<'a> { fn add_assign(&mut self) { if x {} } }\n"
                  "impl<'a, T: Fn(&'a i32) -> i32> Keep<'a, T> {\n  fn new() -> impl Fn() { || {} }\n}\n"
                  "impl<T> Drop for m::Hold<T> where T: Copy { fn drop(&mut self) {} }\n"
                  "impl<F> Call for F where F: for<'x> Fn(&'x i32) { fn call(&self) {} }\n"
                  "impl Show for &'_ mut Part { fn show() {} }\n"
                  "trait Look<'a>: Sized { fn look(&self) -> i32 { 1 } fn other(); }\nfn free() {}\n")
        self.assertEqual([name for _, name in comparison.rust_functions(source)], [
            "Bag::add_assign", "Keep::new", "Hold::drop", "F::call", "Part::show", "Look::look", "Look::other", "free"])

    def test_two_faults_on_one_variable(self) -> None:
        """What rustc said of `drop_through_mut.writes/loop/move`, about `o` both times."""
        case = model.parse_key("string/class/push/loop/move/value")
        again = "error[E0499]: cannot borrow `o` as mutable more than once at a time\n --> p.rs:5:3\n"
        moved = "error[E0505]: cannot move out of `o` because it is borrowed\n --> p.rs:6:3\n"
        source = "fn main() {\n" + "\n" * 9 + "}\n"

        def fault(output: str, quiet: str) -> str:
            tools = comparison.Tools("", self.script("rustc", quiet), self.root)
            verdict = comparison.classify_rust(1, output, source)
            self.assertEqual((verdict.blamed, verdict.functions), (["o"], ["main"]))
            return comparison.second_fault(case, verdict, tools)
        self.assertIn("E0499, E0505", fault(again + moved, "exit 0"))
        # One kind of error may still be two faults.
        self.assertIn("without the event", fault(moved, "echo 'error[E0505]: x' >&2; exit 1"))
        self.assertEqual(fault(moved, "exit 0"), "")

    def test_an_override_that_asks_for_more(self) -> None:
        text = "error[E0308]: method not compatible with trait\n --> p.rs:1:1\n  | ^^ {}\n"
        for note, kind in (("lifetime mismatch", "reject"), ("expected `i32`, found `u8`", "other")):
            self.assertEqual(comparison.classify_rust(1, text.format(note)).kind, kind)

    def test_each_unsafe_caller_ends_one_owner(self) -> None:
        by_route: dict[str, set[str]] = {}
        for case in model.cases():
            by_route.setdefault(case.route, set()).add(case.event)
        for name, events in by_route.items():
            route = model.find_route(name)
            if route.inner or route.unrelated:  # its own fault is the only one
                self.assertEqual(events, {"none"} if name.startswith(("statement_end.", "block_end.", "task_borrow.", "own_beside.", "constructor_lifetime.", "static_storage.", "kept_task.", *model.ADDED_FORMS)) else {"none", "write_after_use"}, name)
                continue
            self.assertEqual("write_second" in events, bool(route.second), name)
            self.assertEqual("ends_second" in events,
                             route.second == "keeps" and route.whole is not None, name)

    def test_the_new_checker_may_accept_nothing_unsound(self) -> None:
        # It names a program without MIR, as it does when today's checker rejects.
        new = self.script("new", "cat <<'END'\n"
                          + report([(name, "accepted") for name in ("main", "read", "yes")])
                          + "END\necho 't.gti:1:1: error[GTI-S2017]: x'; exit 65")
        arguments = comparison.argparse.Namespace(first=None,
            rustc=self.rust_reject, compiler=self.reject, jobs=1, keep=None, json=None, all=False,
            only=["int/class/push/once/none/value"], check=None, new=new, memory="none",
            clang=None, kinds=False, sample=False,
            rust_verdicts=None)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(comparison.run(arguments), 1, output.getvalue())
        self.assertIn("UNSOUND? the new checker accepts int/class/push", output.getvalue())
        arguments.rustc = self.accept
        with contextlib.redirect_stdout(output):
            self.assertEqual(comparison.run(arguments), 0)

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
            arguments = comparison.argparse.Namespace(first=None,
                rustc=rustc or self.accept, compiler=compiler or self.reject, only=only,
                jobs=4, keep=None, json=None, all=False, check=kind, new=None, memory="none",
                clang=None, kinds=False, sample=False,
            rust_verdicts=None)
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

    def test_a_refused_form_that_opens_is_named(self) -> None:
        listed = json.loads(comparison.NOT_GENERATED.read_text(encoding="utf-8"))
        self.assertTrue(listed["not_generated"] and listed["refused"])
        one = {"refused": listed["refused"][:1]}
        same = "".join(f"x.gti:1:1: error[{code}]: text\n" for code in one["refused"][0]["codes"])
        for status, output, count in ((1, same, 0), (0, "", 1), (1, "error[GTI-P0001]: text", 1), (1, "", 1)):
            with self.subTest(status=status, output=output), tempfile.TemporaryDirectory() as folder, \
                    mock.patch.object(comparison, "invoke", return_value=(status, output)):
                self.assertEqual(len(comparison.opened(one, "gti", Path(folder))), count)

    def test_no_definition_replaces_another(self) -> None:
        """A second group of the same name took four shapes out of the run without a word, and a
        second constant changed the programs of others."""
        source = Path(shapes.__file__).read_text(encoding="utf-8")
        names, groups = [], []
        for statement in ast.parse(source).body:
            if isinstance(statement, (ast.FunctionDef, ast.ClassDef)):
                names.append(statement.name)
            elif isinstance(statement, (ast.Import, ast.ImportFrom)):
                names += [name.asname or name.name for name in statement.names]
            elif isinstance(statement, (ast.Assign, ast.AnnAssign)):
                targets = statement.targets if isinstance(statement, ast.Assign) else [statement.target]
                made = {name.id for target in targets for name in ast.walk(target)
                        if isinstance(name, ast.Name) and isinstance(name.ctx, ast.Store)}
                names += made
                if "GROUPS" in made:
                    groups = [key.value for key in statement.value.keys]
        self.assertIn("operators", groups)
        for of_one_kind in (names, groups, [shape.name for shape in shapes.SHAPES]):
            self.assertEqual([name for name, count in Counter(of_one_kind).items() if count > 1], [])

    def test_no_column_is_only_a_number(self) -> None:
        def result(new: str, rust: str, key: str = "int/class/disjoint_cursor.vector_kept/once/none/value", **more) -> comparison.Result:
            return comparison.Result(key, "", comparison.Verdict("reject"), comparison.Verdict(rust),
                                     new=comparison.Verdict(new), new_outcome=more.pop("new_outcome", ""), **more)

        self.assertEqual(comparison.not_counted([result("reject", "reject"), result("unsupported", "accept")]), [])
        self.assertEqual(len(comparison.not_counted([result("reject", "other")])), 1)
        self.assertEqual(len(comparison.not_counted([result("not judged", "reject")])), 1)
        self.assertEqual(len(comparison.not_counted([result("accept", "accept", runs={"-O0": 1})])), 1)
        self.assertEqual(comparison.not_counted([result("accept", "accept", runs={"-O0": 0})]), [])

        recorded = {"commit": "c", "shapes": {"disjoint_cursor": [1, 2, 1, 1]}, "too_strict": [], "without_verdict": {"disjoint_cursor": {"unsupported": 1}}}
        run = [result("reject", "reject"), result("unsupported", "reject"), result("accept", "accept")]
        self.assertEqual(comparison.check_judged(run, recorded), [])
        self.assertEqual(comparison.pairs_since(comparison.judged_by_shape(run + run[:1]), recorded), "3 on c, +1 disjoint_cursor")
        self.assertEqual(len(comparison.check_judged(run[1:], recorded)), 1)
        self.assertEqual(len(comparison.check_judged(run[:2], recorded)), 1)
        strict = result("reject", "accept", new_outcome="too strict")
        self.assertEqual(len(comparison.check_judged(run + [strict], recorded)), 1)
        listed = {**recorded, "too_strict": [{"match": "*/disjoint_cursor.*", "reason": "why"}]}
        self.assertEqual(comparison.check_judged(run + [strict], listed), [])
        # A decided difference that accepts a program excuses no rejection of it.
        late = result("reject", "accept", "int/class/late_reader.local/once/none/value", new_outcome="too strict")
        self.assertEqual(len(comparison.check_judged(run + [late], recorded)), 1)
        behind = comparison.replace(result("unsupported", "accept", late.key), new=comparison.Verdict("unsupported", beside_error="reject"))
        self.assertEqual(len(comparison.not_counted([behind])), 1)
        self.assertEqual(len(comparison.check_judged(run, listed)), 1)

    def test_a_program_that_is_not_valid_gti_is_named(self) -> None:
        def found(message: str, *entries: comparison.Entry, outcome: str = "invalid") -> int:
            verdict = comparison.classify_gti(65, f"t.gti:1:1: error[GTI-S2001]: {message}\nt.gti:2:1: error[GTI-S2017]: x")
            return len(comparison.not_gti([comparison.Result("int/x", outcome, verdict, comparison.Verdict("reject"))],
                                          list(entries)))

        self.assertEqual(found("Undefined name 'panic'."), 1)
        self.assertEqual(found("Override reference lifetime must use the same borrow origin as the base."), 0)
        self.assertEqual(found("Undefined name 'panic'.", comparison.Entry("int/*", "invalid", "why")), 0)
        self.assertEqual(found("Undefined name 'panic'.", comparison.Entry("long/*", "invalid", "why")), 1)

    def test_an_entry_ends_with_the_repair_that_it_waits_for(self) -> None:
        original = comparison.REVIEWED
        self.addCleanup(setattr, comparison, "REVIEWED", original)
        comparison.REVIEWED = self.root / "reviewed.json"
        entry = {"match": "int/*", "outcome": "UNSOUND?", "reason": "why", "issue": 1, "until": "// a repair\n"}
        waiting = self.script("waiting", f'case "$*" in *until-*) exit 1;; esac; exec {self.builds} "$@"')

        def run(compiler: str, **more: object) -> tuple[int, str]:
            comparison.REVIEWED.write_text(json.dumps([{**entry, **more}]), encoding="utf-8")
            arguments = comparison.argparse.Namespace(first=None, rustc=self.rust_reject, compiler=compiler,
                only=["int/class/push/once/none/value"], jobs=1, keep=None, json=None, all=False,
                check="unsound", new=None, memory="none", clang=None, kinds=False, sample=False, rust_verdicts=None)
            with contextlib.redirect_stdout(io.StringIO()) as output:
                return comparison.run(arguments), output.getvalue()

        self.assertEqual(run(waiting)[0], 0)
        status, output = run(self.builds)
        self.assertEqual(status, 1)
        self.assertIn("remove the reviewed entry int/*", output)
        accepted = comparison.Result("int/x", "", comparison.Verdict(""), comparison.Verdict(""), new_outcome="UNSOUND?")
        for more, expected in (({}, False), ({"new": True}, True), ({"new": True, "match": "long/*"}, False)):
            self.assertEqual(comparison.excused(accepted, [comparison.Entry(**{**entry, **more})]), expected)
        with self.assertRaises(ValueError):
            run(waiting, until="", new=True)

    def test_a_full_run_reports_an_entry_that_explains_nothing(self) -> None:
        original = comparison.REVIEWED, comparison.cases
        self.addCleanup(lambda: (setattr(comparison, "REVIEWED", original[0]),
                                 setattr(comparison, "cases", original[1])))
        comparison.REVIEWED = self.root / "reviewed.json"
        comparison.REVIEWED.write_text(json.dumps(
            [{"match": "*", "outcome": "UNSOUND?", "reason": "fixed since"}]), encoding="utf-8")
        comparison.cases = lambda: [model.parse_key("int/class/push/once/none/value")]
        arguments = comparison.argparse.Namespace(first=None,
            rustc=self.accept, compiler=self.accept, only=["*"], jobs=1, keep=None, json=None,
            all=False, check="unsound", new=None, memory="none", clang=None, kinds=False, sample=False,
            rust_verdicts=None)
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


class Breaks(unittest.TestCase):
    """The harness that breaks the checker on purpose."""

    def tree(self, files: dict[str, str]) -> Path:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for name, text in files.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(text)
        return root

    def test_a_break_without_its_anchor_is_named_and_leaves_no_half(self) -> None:
        check = "void f() {\n" + breaks.RUN_ONCE + "}\nvoid printRegionCheck() {\n}\n"
        tree = self.tree({breaks.CHECK: check, "a.cpp": "one two"})
        texts, missing = breaks.broken(tree, [
            breaks.Break("applies", [("a.cpp", "one", "BROKEN")]),
            breaks.Break("half", [("a.cpp", "two", "2"), ("a.cpp", "three", "3")])])
        self.assertEqual(missing, {2})
        self.assertTrue(texts["a.cpp"].endswith("regionBroken(1) two"))

    def test_only_a_wrong_verdict_catches_a_break(self) -> None:
        def report(accepted: int, rejected: int, unsupported: int, more: str = "") -> str:
            counts = f"accepted={accepted} rejected={rejected} unsupported={unsupported}"
            total = accepted + rejected + unsupported
            lines = [f"region-check summary: mir=yes checked={total} {counts}"]
            for number in range(rejected):
                lines += [f"region-check body main [3 {number}]: rejected a=1 b=2",
                          f"region-check reject: kind={more or 'k'} function=main line=4 file=x"]
            lines += [f"region-check body f [3 {9 + n}]: unsupported a=1 b=2" for n in range(unsupported)]
            return "\n".join([*lines, f"region-check total: program={total} bodies={total} {counts} "
                              "skipped-empty=0 skipped-startup=0 verify-us=1"]) + "\n"

        # The program must be rejected, and it is without a break.
        sections = {0: report(1, 1, 0), 1: report(2, 0, 0), 2: report(1, 0, 1), 3: report(1, 1, 0, "other"),
                    4: report(1, 1, 0)}
        text = "".join(f"region-break begin {n}\n{body}region-break end\n" for n, body in sections.items())
        text += "region-break died 5\n" + sections[0]
        kinds = [breaks.Break(str(n), []) for n in range(1, 7)]
        work = Path(self.enterContext(tempfile.TemporaryDirectory()))
        harness = breaks.Harness(Path("gti"), kinds, list(range(1, 7)), "rustc", work)
        with mock.patch.object(breaks, "invoke", return_value=(1, text)), \
                mock.patch.object(breaks, "judge_new", return_value=(Verdict(REJECT), None)):
            harness.ask(0, breaks.Program("report/x", "", REJECT))
        said = {n: breaks.verdict_of(result, "") for n, result in harness.results.items()}
        self.assertEqual(said, {
            1: "report/x accepted", 2: "nothing (unsupported in 1)",
            3: "nothing (rejected at another place in 1)", 4: "nothing", 5: "nothing (crash in 1)",
            6: "nothing (no program reaches it)"})

    def test_an_accepted_wrong_function_catches_a_break(self) -> None:
        def text(main: str) -> str:
            return report((("put", "unsupported"), ("main", main)))
        output = "".join(f"region-break begin {n}\n{text(main)}region-break end\n"
                         for n, main in enumerate(("unsupported", "accepted", "unsupported")))
        for function, caught in (("main", "report/x accepted in main"), ("put", ""), ("", "")):
            harness = breaks.Harness(Path("gti"), [breaks.Break(str(n), []) for n in (1, 2)], [1, 2], "rustc",
                                     Path(self.enterContext(tempfile.TemporaryDirectory())))
            with mock.patch.object(breaks, "invoke", return_value=(0, output)), \
                    mock.patch.object(breaks, "judge_new", return_value=(Verdict(breaks.UNSUPPORTED), None)):
                harness.ask(0, breaks.Program("report/x", "", REJECT, function=function))
            self.assertEqual([r.caught for r in harness.results.values()], [caught, ""])



class NotesOfErrors(unittest.TestCase):
    """Some errors are about lifetimes only if their own note says so."""

    KINDS = {
        "error[E0308]: mismatched types\n --> a.rs:1:1\n":
            "  = note: one type is more general than the other\n",
        "error: `impl` item signature doesn't match `trait` item signature\n --> a.rs:1:1\n":
            "  = help: the lifetime requirements from the `impl` do not correspond to\n",
        "error[E0053]: method not compatible with trait\n --> a.rs:1:1\n":
            "  = note: lifetime mismatch\n"}

    def kind(self, output: str) -> str:
        return comparison.classify_rust(1, output + "error: aborting due to 1 previous error\n").kind

    def test_the_note_decides(self) -> None:
        for error, note in self.KINDS.items():
            with self.subTest(error=error):
                self.assertEqual(self.kind(error), comparison.OTHER)
                self.assertEqual(self.kind(error + note), REJECT)

    def test_the_note_of_another_error_does_not_count(self) -> None:
        for error, note in self.KINDS.items():
            with self.subTest(error=error):
                self.assertEqual(self.kind(error + note + error), comparison.OTHER)
                self.assertEqual(self.kind(error + error + note), comparison.OTHER)
                self.assertEqual(self.kind(error + note + error + note), REJECT)


class TypeKinds(unittest.TestCase):
    """A kind of type that nobody thought of must not stay out of the comparison."""

    SOURCE = Path(__file__).resolve().parents[2]

    def test_each_kind_of_type_has_a_row_or_a_reason(self):
        text = (self.SOURCE / "include/gti/semantic_core.h").read_text()
        body = re.search(r"struct SemanticType \{\s*enum Kind \{(.*?)\}", text, re.S)[1]
        kinds = set(re.findall(r"^\s*(\w+),", body, re.M))
        self.assertGreater(len(kinds), 20)
        self.assertEqual(kinds, set(shapes.TYPE_KINDS))
        for rows in shapes.TYPE_KINDS.values():
            if isinstance(rows, tuple):
                self.assertLessEqual(set(rows), set(shapes.KIND_ROWS))

    def test_each_generic_library_type_has_a_row_or_a_reason(self):
        found = set()
        for file in (self.SOURCE / "stdlib").rglob("*.gti"):
            found |= set(re.findall(r"^ *(?:export )?(?:\[\[[^\n]*\]\] )?"
                                    r"(?:class|struct|enum|enum class|interface) (\w+)<",
                                    file.read_text(), re.M))
        self.assertGreater(len(found), 150)
        named = set(shapes.KIND_ROWS) | {name for row in shapes.KIND_ROWS.values()
                                         for name in re.findall(r"std::(?:\w+::)*(\w+)<", row[0])}
        self.assertEqual(sorted(found - named - set(shapes.LIBRARY_ROWS)), [])
        self.assertEqual(sorted(set(shapes.LIBRARY_ROWS) - found), [])

    def test_no_type_is_left_open(self):
        for name, reason in (shapes.TYPE_KINDS | shapes.LIBRARY_ROWS).items():
            self.assertTrue(reason and "no row yet" not in reason, name)
            for view in re.findall(r"library_view\.(\w+)", str(reason)):
                self.assertIn(view, shapes.VIEWS, name)




class StrictMutationQualification(unittest.TestCase):
    def test_no_mir_is_not_a_mutant_acceptance(self):
        text = ("region-check summary: mir=no checked=0 accepted=0 rejected=0 unsupported=0\n"
                "region-check total: program=0 bodies=0 accepted=0 rejected=0 unsupported=0 skipped-empty=0 skipped-startup=0 verify-us=1\n")
        self.assertEqual(breaks.judged(text)[0], breaks.DEAD)

    def test_ambiguous_anchor_is_missing_in_strict_mode(self):
        with tempfile.TemporaryDirectory() as folder:
            tree = Path(folder)
            check = tree / breaks.CHECK
            check.parent.mkdir(parents=True)
            check.write_text("void f() {\n" + breaks.RUN_ONCE + "}\nvoid printRegionCheck() {\n}\n")
            (tree / "a.cpp").write_text("one one")
            _, missing = breaks.broken(tree, [breaks.Break("ambiguous", [("a.cpp", "one", "BROKEN")])], strict=True)
            self.assertEqual(missing, {1})

    def test_strict_build_stops_before_writing_missing_mutations(self):
        import argparse
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as folder:
            args = argparse.Namespace(tree=Path(folder), lists=[], strict=True, sources_to=Path(folder), jobs=1)
            with mock.patch.object(breaks, "breaks_of", return_value=[]), mock.patch.object(breaks, "broken", return_value=({"changed.cpp": "changed"}, {3})), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(breaks.build(args), 1)
            self.assertFalse((Path(folder) / "changed.cpp").exists())


if __name__ == "__main__":
    unittest.main()
