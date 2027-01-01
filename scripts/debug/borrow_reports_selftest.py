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
from debug import borrow_routes, region_check
from debug.rust_borrow_comparison import NOT_REACHED, UNSUPPORTED, Verdict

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
    def test_a_closure_has_a_name_as_in_the_report(self) -> None:
        found = tool.declarations("int main() {\n  auto f = [mut &x](int a) -> int { if (a) { return x[0]; } return 1; };\n"
                                     "  return y[1](2);\n}\n")
        self.assertEqual(sorted(found), ["closure-1", "main"])
        self.assertEqual(found["closure-1"][1], "if (a) { return x[0]; } return 1;")

    def test_every_file_belongs_to_an_entry(self):
        entries = tool.load()
        programs = {entry.program for entry in entries}
        rust = {entry.rust_file for entry in entries if "verdict" in entry.rust}
        for folder, pattern, known in ((tool.RIGHT_TODAY, "*.gti", programs),
                                       (tool.SLOW_REPORTS, "*.gti", programs),
                                       (tool.DATA, "**/*.gti", programs),
                                       (tool.DATA, "**/*.rs", rust)):
            self.assertEqual({p for p in folder.glob(pattern)} - known, set())
        self.assertEqual({path for path in rust if not path.exists()}, set())

    def test_known_gaps_are_where_the_programs_are(self):
        known = tool.gaps("current")
        for entry in tool.reported():
            # Today's checker is also wrong about what only the new checker gets right.
            gap = entry.program.parent in (tool.DATA / "gaps", tool.RIGHT_WITH_REGIONS)
            self.assertEqual(gap, entry.name in known, entry.name)
        for name, gap in known.items():
            self.assertTrue(gap["report"], name)

    def test_the_order_of_globals_tells_two_programs_apart(self):
        with tempfile.TemporaryDirectory() as folder:
            pair = []
            for name, order in (("a", "Text one = make();\nText two{};\n"), ("b", "Text two{};\nText one = make();\n")):
                path = Path(folder, f"{name}.gti")
                path.write_text(order + "int main() { return 0; }\n")
                pair.append(tool.Entry(name, "reject", "why", path))
            self.assertEqual(list(tool.declarations(pair[0].program.read_text())), ["one", "two", "main"])
            for function, same in (("one", False), ("main", True)):
                pair[0].place = {"in": function, "lines": [1], "origin": "source"}
                self.assertEqual(tool.same_place(*pair), same)

    def test_reports_covered_elsewhere_name_an_existing_test(self):
        for item in json.loads((tool.DATA / "elsewhere.json").read_text()):
            self.assertTrue(item["reason"])
            for test in item["tests"]:
                self.assertTrue((tool.ROOT / test).exists(), test)

    def test_a_reviewer_may_add_programs(self):
        with tempfile.TemporaryDirectory() as folder:
            Path(folder, "lc99_new.gti").write_text(
                "// RULE: LC-99\n// EXPECT: reject\n// PAIR: lc99_new_ok\n// WHY: new.\n"
                "int main() { return 0; }\n")
            entry, = tool.reviewed(Path(folder))
        self.assertEqual((entry.expect, entry.report), ("reject", "RFC 0021 LC-99"))
        self.assertEqual(entry.pair, "reviewer/lc99_new_ok")


class CheckTest(unittest.TestCase):
    def entry(self, name="a", expect="reject", **kwargs):
        kwargs.setdefault("rust", {"none": "no equivalent"})
        if expect == "reject":
            kwargs.setdefault("place", {"in": "main", "lines": [2], "origin": "source"})
        return tool.Entry(name, expect, "why", Path(f"{name}.gti"), **kwargs)

    def test_a_rejected_program_needs_a_valid_pair(self):
        good = self.entry("b", "accept")
        with mock.patch.object(tool, "same_place", lambda *_: False):
            tool.check([self.entry(pair="b"), good])
        for pair in (None, "missing", "a"):
            with self.assertRaisesRegex(ValueError, "valid pair"):
                tool.check([self.entry(pair=pair), good])

    def test_a_rejected_program_needs_a_place(self):
        good = self.entry("b", "accept")
        with self.assertRaisesRegex(ValueError, "place"):
            tool.check([self.entry(pair="b", place=None), good])
        with self.assertRaisesRegex(ValueError, "place"):
            tool.check([self.entry("b", "accept", place={"in": "main", "lines": [2]})])

    def test_a_place_says_where_it_came_from(self):
        good = self.entry("b", "accept")
        for origin in ({}, {"origin": "the checker"}):
            with self.assertRaisesRegex(ValueError, "came from"):
                tool.check([self.entry(pair="b", place={"in": "main", "lines": [2], **origin}),
                            good])

    def test_a_place_is_not_in_a_function_that_the_valid_pair_shares(self):
        program = ("struct View { int& v; View(int& v) : v(v) { %s } };\n"
                   "int far() { return %d; }\nint near(int x) { return far() + %d; }\n"
                   "int one() { View v{1}; return 0; }\nint two(int x) { return near(x); }\n")
        with tempfile.TemporaryDirectory() as folder:
            def same(function, *ours):
                paths = [Path(folder, "a.gti"), Path(folder, "b.gti")]
                for path, values in zip(paths, (ours, ("", 1, 1))):
                    path.write_text(program % values)
                bad, good = self.entry(pair="b"), self.entry("b", "accept")
                bad.program, good.program = paths
                bad.place = {"in": function, "lines": [2], "origin": "source"}
                return tool.same_place(bad, good)

            self.assertTrue(same("two", "", 1, 1))
            self.assertFalse(same("far", "", 2, 1))
            # A difference in what the function names counts, one further away does not.
            self.assertFalse(same("near", "", 2, 1))
            self.assertTrue(same("two", "", 2, 1))
            self.assertFalse(same("one", "v = 2;", 1, 1))
            self.assertFalse(same("View::constructor", "v = 2;", 1, 1))
            with self.assertRaisesRegex(ValueError, "no function"):
                same("three", "", 1, 1)

    def test_every_recorded_place_can_tell_the_programs_apart(self):
        entries = tool.load()  # refuses one that cannot
        entry = next(e for e in entries if e.name == "pr930_function_pointer_writes_global")
        entry.place["in"] = "read"
        with self.assertRaisesRegex(ValueError, "read is the same"):
            tool.check(entries)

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
        # With the new checker as the default, no list excuses an internal error.
        for got in ("ice", "crash"):
            self.assertEqual(problems("ice", "ice"), [])
            listed = {"a": {"name": "a", "got": got}}
            self.assertIn("internal error", tool.judge(entries, {"a": got}, listed, enforcing=True)[0].problem)
        # Only a false error elsewhere rejects it, and the list says so.
        self.assertEqual(problems("reject", "reject"), [])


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
            with mock.patch.object(tool, "gaps", lambda *_: listed), \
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

    def test_a_selected_checker_must_prove_that_it_ran(self):
        with self.assertRaisesRegex(ValueError, "lacks"):
            self.run_tool("accept", "--proof", "checker: new", "--compiler-arg=--proev")
        gaps = [(name, "accept") for name in self.names("reject")]
        status, _ = self.run_tool("accept", "--proof", "checker: new", "--compiler-arg=--prove",
                                  gaps=gaps)
        self.assertEqual(status, 0)


SOURCE = "int helper(int x) {\n  return x;\n}\nint main() {\n  return helper(0);\n}\n"
MIR = "function @0 x definition=declaration y\nbody kind=3 owner=0 x\n    term 1 value=- a\n" + "".join(
    f"function @{owner} x definition=source y\nbody kind=3 owner={owner} x\n    {code}\n"
    for owner, code in ((1, "i1 op"), (2, "term 1 value=v1 a"), (3, "term 1 value=- a"))) + "body kind=7 owner=3 x\n    i1 op\n"


def report(bodies=(("helper", "accepted"), ("main", "accepted")), mir="yes", errors=(5,),
           file="a.gti", **changes):
    """What the new checker prints, with some numbers replaced."""
    verdicts = [verdict for _, verdict in bodies]
    counts = {name: verdicts.count(name) for name in tool.region_check.VERDICTS}
    skipped = 2 if bodies else 0  # an empty body and the start of the program
    numbers = {"program": len(bodies) + skipped, "bodies": len(bodies), **counts,
               "skipped-empty": skipped // 2, "skipped-startup": skipped // 2,
               "verify-us": "1.5", **changes}
    lines = [f"region-check summary: mir={mir} checked={len(bodies)} "
             + " ".join(f"{name}={count}" for name, count in counts.items())]
    for number, (name, verdict) in enumerate(bodies, 1):
        lines.append(f"region-check body {name} [3 {number}]: {verdict} points=1")
        if verdict == "rejected":
            lines += [f"region-check reject: kind=x function={name} line={line or 0} column=0 "
                      f"borrow-line=0 borrow-column=0 file={file}" for line in errors]
    total = " ".join(f"{name}={count}" for name, count in numbers.items() if count is not None)
    return "\n".join([*lines, f"region-check total: {total}", ""])


class NewCheckerTest(unittest.TestCase):
    """The new checker has a verdict only if its own report says so."""

    ENTRY = tool.Entry("a", "reject", "why", Path("a.gti"), place={"in": "main", "lines": [5]})

    def got(self, output, status=0, mir=MIR, entry=ENTRY):
        return tool.shadow_verdict(entry, status, output, SOURCE, mir).kind

    def rejected(self, **changes):
        return report((("helper", "accepted"), ("main", "rejected")), **changes)

    def test_a_complete_report_is_the_verdict(self):
        today = "error[GTI-S2017]: today's checker\n"
        # What today's checker says changes nothing, but it leaves no MIR to compare with.
        self.assertEqual(self.got(report() + today, status=1), "accept")
        self.assertEqual(self.got(report() + today, status=1, mir=None),
                         "accepted, bodies not confirmed")
        self.assertEqual(self.got(self.rejected() + today, status=1, mir=None), "reject")
        self.assertEqual(self.got(self.rejected()), "reject")
        self.assertEqual(self.got(report((("helper", "accepted"), ("main", "unsupported")))),
                         UNSUPPORTED)
        self.assertEqual(self.got(report((("helper", "accepted"), ("main", "unsupported"))),
                                  mir=None), "unsupported, bodies not confirmed")
        self.assertEqual(self.got(report((), mir="no") + today, status=1, mir=None),
                         NOT_REACHED)

    def test_what_the_checker_says_behind_a_stop(self):
        def said(verdict, mark):
            return report((("helper", "accepted"), ("main", verdict))).replace("region-check ", mark)
        for mark in ("past-refusal ", "beside-error "):
            self.assertEqual(tool.behind_stop(self.ENTRY, said("accepted", mark)), tool.ACCEPT)
            self.assertEqual(tool.behind_stop(self.ENTRY, said("unsupported", mark)), "unsupported")
            # A report that is cut off says nothing.
            self.assertEqual(tool.behind_stop(self.ENTRY, said("accepted", mark).replace("verify-us", "")), "nothing")
        # The verdict beside today's result is not the one behind the stop.
        self.assertEqual(tool.behind_stop(self.ENTRY, said("accepted", "region-check ")), "nothing")

    def test_the_wrong_function_is_never_accepted_beside_an_unsupported_one(self):
        half = report((("helper", "unsupported"), ("main", "accepted")))
        for mir in (MIR, None):
            self.assertEqual(self.got(half, mir=mir), tool.WRONG_FUNCTION)
        # It fails even if it is listed, and it counts as accepted.
        known = {"a": {"got": tool.WRONG_FUNCTION, "report": "#1"}}
        self.assertEqual(len(tool.judge([self.ENTRY], {"a": tool.WRONG_FUNCTION}, known)), 1)
        self.assertTrue(tool.WRONG_FUNCTION.startswith(tool.ACCEPT))
        # One instance of a generic function that is not judged may be the wrong one.
        two = report((("helper", "accepted"), ("main", "unsupported"), ("main", "accepted")))
        self.assertEqual(self.got(two), UNSUPPORTED)
        # In a right program every function may be accepted.
        right = tool.Entry("a", "accept", "why", Path("a.gti"))
        self.assertEqual(self.got(half, entry=right), UNSUPPORTED)

    def test_an_acceptance_that_todays_error_takes_back_is_a_class_of_its_own(self):
        bodies = (("helper", "accepted"), ("main", "unsupported"))
        reason = "region-check unsupported: today's checker reported an error in the body: 1 bodies\n"
        for output, want in ((reason, tool.TAKEN_BACK),
                             (reason + "region-check unsupported: a call of a closure: 1 bodies\n",
                              UNSUPPORTED)):
            self.assertEqual(self.got(
                "error[GTI-S2017]: today's checker\n" + report(bodies) + output, status=1), want)
        # It is right about a valid program, and would be wrong about any other.
        for expect, failures in (("accept", 0), ("reject", 1)):
            entry = tool.Entry("a", expect, "why", Path("a.gti"))
            self.assertEqual(len(tool.judge([entry], {"a": tool.TAKEN_BACK}, {})), failures)

    def test_a_missing_partial_or_unreadable_report_judges_nothing(self):
        whole = report()
        for output in ("", "region-check summary: mir=yes\n", whole.split("region-check total")[0],
                       whole[whole.index("region-check total"):], whole + whole,
                       whole.replace("mir=yes", "mir=maybe"), whole[:-10],
                       report(accepted="two"), report(rejected=None), report(unsupported=1),
                       whole.replace("region-check body main [3 2]", "region-check body main [3 1]"),
                       whole.replace("region-check body main", "note main")):
            self.assertEqual(self.got(output), tool.NOT_JUDGED, output)
            # Nor does today's rejection stand in for it.
            self.assertEqual(self.got(output + "\nerror[GTI-S2017]: no\n", status=1),
                             tool.NOT_JUDGED, output)

    def test_a_report_that_leaves_out_a_body_judges_nothing(self):
        only_main = report((("main", "accepted"),))
        self.assertEqual(self.got(only_main), tool.NOT_JUDGED)
        signature = "std::function<for<lifetime z> int(View<z>)> f<lifetime a>(View<a> x) { return g; }"
        self.assertEqual(region_check.FUNCTION.findall(signature + "\nint h(int& x) { return x; }"), ["h"])
        # Without MIR the functions of the source are known.
        self.assertEqual(self.got(only_main, mir=None), tool.NOT_JUDGED)
        self.assertEqual(self.got(report(program=5)), tool.NOT_JUDGED)
        self.assertEqual(self.got(report(program=None)), tool.NOT_JUDGED)
        self.assertEqual(self.got(report(**{"skipped-empty": None})), tool.NOT_JUDGED)
        self.assertEqual(self.got(report(), mir=MIR + "body kind=4 owner=9 x\n    i1 op\n"),
                         tool.NOT_JUDGED)

    def test_a_program_that_compiled_unseen_is_its_own_failure(self):
        for output in (report((), mir="no"), report((), mir="yes"), report(mir="no")):
            self.assertEqual(self.got(output), tool.UNCHECKED)
            self.assertEqual(self.got(output, mir=None), tool.UNCHECKED)
        # The checker takes its verdicts back when the analysis fails after them.
        for line in ("region-check NOT JUDGED: the MIR is not valid\n", "region-check NOT JUDGED\n"):
            self.assertEqual(self.got(report() + line), tool.UNCHECKED)
            self.assertEqual(self.got(self.rejected() + line
                                      + "error[GTI-S2017]: today's checker\n", status=1), tool.UNCHECKED)
        # A program that today's compiler refuses early is not built at all.
        refused = "error[GTI-S2048]: no such thing\nregion-check NOT JUDGED: no such thing\n"
        self.assertEqual(self.got(refused, status=1, mir=None), NOT_REACHED)
        self.assertEqual(self.got(refused, status=0, mir=None), tool.UNCHECKED)
        named = refused.replace("JUDGED: ", "JUDGED: refused today: ")
        self.assertEqual(self.got(named, status=1, mir=None), NOT_REACHED)
        self.assertEqual(self.got(named, status=0, mir=None), tool.UNCHECKED)
        entry = next(iter(tool.reported()))
        known = {entry.name: {"got": tool.UNCHECKED}}
        self.assertEqual(len(tool.judge([entry], {entry.name: tool.UNCHECKED}, known)), 1)

    def test_every_route_needs_a_verdict_on_the_program_itself(self):
        def said(output, status=0):
            return borrow_routes.verdict_of_main(status, output)
        library = report((("keep", "accepted"),))
        self.assertEqual(said(library + report()), "accept")
        self.assertEqual(said(self.rejected(), 1), "reject")
        self.assertEqual(said(library), tool.UNCHECKED)
        self.assertEqual(said(library + report((), mir="no")), tool.UNCHECKED)
        self.assertEqual(said("", 1), NOT_REACHED)
        self.assertEqual(said(report() + "region-check NOT JUDGED: no\n"), tool.UNCHECKED)
        linked = "region-check linked: bodies=2 by-declaration=0 unaccounted="
        self.assertEqual(said(report() + linked + "0\n"), "accept")
        self.assertEqual(said(report() + linked + "1\n"), tool.UNCHECKED)
        unsure = report((("main", "unsupported"),))
        reason = "region-check unsupported: {}: 1 bodies\n"
        for why, want in (("today's checker reported an error in the body", "taken back"),
                          ("a closure", "unsupported")):
            self.assertEqual(said(unsure.replace("region-check total", reason.format(why)
                                                 + "region-check total")), want)

    def test_an_internal_error_wins_over_a_rejection(self):
        ice = "error[GTI-B0001]: Internal compiler error\n"
        for output, status, kind in ((self.rejected() + ice, 1, "ice"), (ice + self.rejected(), 0, "ice"),
                                     (self.rejected(), 1, "ice"), (self.rejected(), -6, "crash"),
                                     (self.rejected(), 139, "crash"), (self.rejected(), -1, "over limit")):
            self.assertEqual(self.got(output, status=status), kind)

    def test_a_rejection_must_be_where_the_rule_is_broken(self):
        self.assertEqual(self.got(self.rejected(errors=(4,))), tool.WRONG_PLACE)
        self.assertEqual(self.got(self.rejected(errors=(4, 5))), "reject")
        self.assertEqual(self.got(self.rejected(errors=(None,))), tool.NO_PLACE)
        self.assertEqual(self.got(self.rejected(file="/lib/std/vector.gti")), tool.WRONG_PLACE)
        self.assertEqual(self.got(self.rejected(errors=())), tool.NOT_JUDGED)
        helper = report((("helper", "rejected"), ("main", "accepted")))
        self.assertEqual(self.got(helper), tool.WRONG_PLACE)
        unknown = tool.Entry("reviewer/a", "reject", "why", Path("a.gti"))
        self.assertEqual(self.got(helper, entry=unknown), tool.NO_PLACE)


# Today's checker rejects everything; the first argument says what the new one prints.
SHADOW = """#!{python}
import os, pathlib, sys
sys.path.insert(0, {scripts!r})
from debug import region_check
from debug.borrow_reports_selftest import report
program = pathlib.Path(next(a for a in sys.argv if a.endswith(".gti")))
source = program.read_text()
mode = sys.argv[1]
assert os.environ["GTI_REGION_CHECK"] == "all"
names = sorted({{"main", *region_check.FUNCTION.findall(source)}})
if mode == "silent":
    print("region-check summary: mir=yes checked=1 accepted=1 rejected=0 unsupported=0")
elif mode == "plain":  # it leaves out methods, constructors and lambdas, and writes no MIR
    print(report([(name, "accepted") for name in names]))
elif mode == "partial":
    print(report([("other", "accepted")]))
elif mode != "nothing":
    line = {{"reject": 0, "elsewhere": 1, "right": 12}}[mode]
    print(report([(name, "rejected") for name in names], errors=(line,), file=program.name))
print("error[GTI-S2017]: today's checker rejects it")
sys.exit(1)
"""


class NewCheckerRunTest(unittest.TestCase):
    """The whole command with stand-ins that must never pass."""

    def run_tool(self, mode, *options, known=None):
        with tempfile.TemporaryDirectory() as folder:
            compiler = Path(folder, "gti")
            compiler.write_text(SHADOW.format(
                python=sys.executable, scripts=str(Path(__file__).resolve().parents[1])))
            compiler.chmod(0o755)
            real = tool.invoke
            # The mode takes the place of the source file, as above.
            def invoke(command, cwd):
                at = command.index(str(compiler.resolve())) + 1
                return real([*command[:at], mode, *command[at:]], cwd)
            output = io.StringIO()
            with mock.patch.object(tool, "invoke", invoke), \
                    mock.patch.object(tool, "gaps", lambda *_: known or {}), \
                    contextlib.redirect_stdout(output):
                status = tool.main(["run", "--checker", "new", "--compiler", str(compiler),
                                    "--no-run", *options])
        return status, output.getvalue()

    def count(self, *globs):
        return sum(any(e.name.startswith(g) for g in globs) for e in tool.reported())

    def test_a_checker_that_judged_nothing_is_right_for_no_program(self):
        for mode in ("nothing", "silent", "partial"):
            status, output = self.run_tool(mode, "--only", "i46_*")
            self.assertEqual(status, 1)
            self.assertEqual(output.count("did not judge it"), self.count("i46_"), output)
            self.assertNotIn("1 right", output)

    def test_an_acceptance_without_mir_is_right_for_no_program(self):
        status, output = self.run_tool("plain", "--only", "i46_*")
        self.assertEqual(status, 1)
        self.assertEqual(output.count("got: accepted, bodies not confirmed"),
                         self.count("i46_"), output)
        self.assertEqual(output.count(": 0 right"), 2, output)
        rejected = sum(e.name.startswith("i46_") and e.expect == "reject"
                       for e in tool.reported())
        self.assertIn(f"  {rejected} of the {rejected} judged programs that must be rejected are accepted", output)

    def test_a_rejection_with_its_pair_proves_nothing(self):
        # Selecting the rejected program measures its valid pair as well.
        status, output = self.run_tool("right", "--only", "i46_view_field_returned")
        self.assertEqual(status, 1)
        self.assertIn("got: rejected with its pair", output)
        self.assertIn("must reject: 0 right", output)

    def test_a_rejection_without_a_place_is_not_right(self):
        program = "i46_view_field_returned"
        status, output = self.run_tool("reject", "--only", program)
        self.assertEqual(status, 1)
        self.assertIn("must reject: 0 right, 1 rejected without a place", output)

    def test_an_entry_for_todays_checker_is_not_judged(self):
        names = [e.name for e in tool.reported() if e.only_today]
        self.assertTrue(names)
        _, output = self.run_tool("right", *(x for name in [*names, "i46_*"] for x in ("--only", name)))
        self.assertIn(f"{self.count('i46_')} programs", output)
        with self.assertRaisesRegex(ValueError, names[0]):
            self.run_tool("right", "--only", names[0], known={names[0]: {"got": "accept", "report": "x"}})

    def test_a_false_rejection_beside_the_right_one_is_shown(self):
        entry = next(e for e in tool.reported() if e.name == "i1438_destructor_frees")
        def at(function, line):
            return tool.region_check.Rejection("x", function, f"{entry.name}.gti", line)
        verdict = tool.placed(entry, [at("main", entry.place["lines"][0]), at("Holder::consumed", 10)])
        self.assertEqual((verdict.kind, verdict.message), ("reject", "Holder::consumed:10"))

    def test_a_rejection_at_another_place_fails(self):
        status, output = self.run_tool("elsewhere", "--only", "i46_view_field_returned")
        self.assertIn("got: wrong place", output)
        self.assertEqual(status, 1)




class StrictQualification(unittest.TestCase):
    def test_fatal_compiler_outcomes_precede_instance_audit(self):
        entry = tool.Entry("a", "reject", "why", Path("a.gti"),
                           place={"in": "main", "lines": [1]})
        for status, output, expected in (
                (1, "error[GTI-B0001]: Internal compiler error\n", "ice"),
                (0, "error[GTI-B0001]: Internal compiler error\n", "ice"),
                (2, "", "ice"), (-6, "", "crash"), (139, "", "crash"),
                (-1, "", "over limit")):
            with self.subTest(expected=expected):
                verdict = tool.shadow_verdict(entry, status, output, "", None, strict=True)
                self.assertEqual(verdict.kind, expected)
        for fatal in tool.BROKEN:
            for report in (None, region_check.Report(True, {"unsupported": 1})):
                with self.subTest(fatal=fatal, report=report), \
                     mock.patch.object(tool, "judge_new", return_value=(
                         Verdict(fatal, message="fatal compiler outcome"), report)), \
                     mock.patch.object(region_check, "audit_instances") as audit:
                    verdict = tool.shadow_verdict(entry, 1, "", "", None, strict=True)
                    self.assertEqual((verdict.kind, verdict.message),
                                     (fatal, "fatal compiler outcome"))
                    audit.assert_not_called()

    def test_measure_cannot_replace_fatal_outcome_with_foreign_site(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            source = work / "original.gti"
            source.write_text("int main() { return 0; }")
            entry = tool.Entry("a", "reject", "why", source,
                               place={"in": "main", "lines": [1]})
            options = tool.Options(["gti"], new=True, execute=True, strict=True)
            report = region_check.Report(True, {}, rejections=[
                region_check.Rejection("loan", "main", "/imports/a.gti", 1)])
            for expected in ("accept", "reject"):
                entry = tool.Entry("a", expected, "why", source,
                                   place={"in": "main", "lines": [1]})
                for fatal in tool.BROKEN:
                    with self.subTest(fatal=fatal, expected=expected), \
                         mock.patch.object(tool, "invoke", return_value=(0, "")) as invoke, \
                         mock.patch.object(tool, "shadow_verdict", return_value=Verdict(
                             fatal, message="fatal compiler outcome")), \
                         mock.patch.object(region_check, "read", return_value=report):
                        measured = tool.measure(entry, options, work)
                        self.assertEqual((measured.got, measured.verdict.message),
                                         (fatal, "fatal compiler outcome"))
                        self.assertTrue(all("-O0" not in call.args[0]
                                            for call in invoke.call_args_list))
                        self.assertTrue(tool.judge([entry], {entry.name: fatal},
                            {entry.name: {"got": fatal}}, strict=True))

    def test_strict_measure_rejects_foreign_same_basename(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            source = work / "original.gti"
            source.write_text("int main() { return 0; }")
            entry = tool.Entry("a", "reject", "why", source,
                               place={"in": "main", "lines": [1]})
            options = tool.Options(["gti"], new=True, execute=False, strict=True)
            for file, expected in ((str(work / "a.gti"), "reject"),
                                   ("/imports/a.gti", tool.WRONG_PLACE)):
                report = region_check.Report(True, {}, rejections=[
                    region_check.Rejection("loan", "main", file, 1)])
                with mock.patch.object(tool, "invoke", return_value=(0, "")), \
                     mock.patch.object(tool, "shadow_verdict", return_value=Verdict("reject")), \
                     mock.patch.object(region_check, "read", return_value=report):
                    self.assertEqual(tool.measure(entry, options, work).got, expected)

    def test_primary_sites_preserve_location_and_file_identity(self):
        def report(file, line=5, column=1):
            return region_check.Report(True, {}, rejections=[
                region_check.Rejection("loan", "main", file, line, column=column)])
        first = tool.primary_sites(report("/tmp/a.gti"), Path("/tmp/a.gti"))
        self.assertEqual(first, tool.primary_sites(report("/src/original.gti"), Path("/src/original.gti")))
        for changed in (report("wrong.gti"), report("/imports/a.gti"), report("/tmp/a.gti", 6),
                        report("/tmp/a.gti", column=2)):
            self.assertNotEqual(first, tool.primary_sites(changed, Path("/tmp/a.gti")))
        self.assertNotEqual(first, tool.primary_sites(region_check.Report(True, {}), Path("/tmp/a.gti")))

    def test_strict_rejection_requires_all_primary_sites(self):
        entry = tool.Entry("a", "reject", "why", Path("a.gti"),
                           place={"in": "main", "lines": [5]})
        good = region_check.Rejection("loan", "main", "a.gti", 5)
        for extra in (region_check.Rejection("loan", "main", "a.gti", 100),
                      region_check.Rejection("loan", "main", "other.gti", 5),
                      region_check.Rejection("loan", "main", "a.gti", None)):
            report = region_check.Report(True, {"accepted": 0, "rejected": 2, "unsupported": 0},
                                         rejections=[good, extra])
            with mock.patch.object(tool, "judge_new", return_value=(Verdict("reject"), report)), \
                 mock.patch.object(region_check, "audit_instances"):
                result = tool.shadow_verdict(entry, 0, "", "", None, strict=True)
            self.assertTrue(result.kind != "reject" or result.message, extra)

    def test_strict_mixed_unsupported_is_unjudged(self):
        entry = tool.Entry("a", "reject", "why", Path("a.gti"),
                           place={"in": "main", "lines": [5]})
        report = region_check.Report(True, {"accepted": 0, "rejected": 1, "unsupported": 1},
                                     rejections=[region_check.Rejection("loan", "main", "a.gti", 5)])
        with mock.patch.object(tool, "judge_new", return_value=(Verdict("reject"), report)), \
             mock.patch.object(region_check, "audit_instances"):
            result = tool.shadow_verdict(entry, 0, "", "", None, strict=True)
        self.assertEqual(result.kind, tool.NOT_JUDGED)

    def test_known_gap_and_taken_back_are_not_qualification(self):
        entry = next(entry for entry in tool.load() if entry.expect == "accept")
        for got in ("unsupported", tool.TAKEN_BACK, "ice", "new unknown verdict"):
            findings = tool.judge([entry], {entry.name: got}, {entry.name: {"got": got}}, strict=True)
            self.assertEqual(len(findings), 1)
        self.assertEqual(tool.judge([entry], {entry.name: "accept"}, {}, strict=True), [])

    def test_strict_disallows_skips_gaps_and_subsets(self):
        import contextlib
        import io
        for option in (["--no-run"], ["--gaps"], ["--only", "one"]):
            with self.assertRaises(SystemExit) as caught, contextlib.redirect_stderr(io.StringIO()):
                tool.main(["run", "--strict", *option])
            self.assertEqual(caught.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
