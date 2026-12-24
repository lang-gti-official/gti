#!/usr/bin/env python3
"""No native refusal where the interpreter completes, and the same value
(RFC 0020 Phase 6).

    refusals.py GTI OUT --sets FILE... [--jobs J] [--allow-g4-known]
                [--baseline FILE | --write-baseline FILE] [--sweep]

The sets are the verifier's v60 to v67, v69 to v73, v75 to v82, read as they are;
refusals.json names each with its sha256, and another list or content stops
before the first program. (Its call_places names v68, which callsites.py
runs.) v70 counts destructor calls (P6-DROP). A hand value of -1 is none. Each program is a helper. The macro calls it and returns its value
as text, so the value itself is in the compiled program and is compared:

  ordinary       helper() in a normal program at -O0 and -O3
  interpreter    the macro, nothing saved
  native         the macro, nothing saved
  cold           native, saving into an empty private namespace
  library        the saved library loaded and run
  replay         the saved result

Every native run must give the interpreter's exit code, executions (steps,
failure, position), messages, value and MIR, on the native engine. Then:

complete      the interpreter ran it to a value, which is the ordinary
              program's at both levels, or the hand value where the ordinary
              backend cannot build the program (GTI-B0003, pinned)
no-reference  it has a value on both engines, but neither an ordinary nor a
              hand value to compare it with
no-value      it ran to its end, but the build fails on both engines alike
both-fail     it fails before a value, on both engines alike
g4-known      a program that refusals.json names under g4_known, refused by
              every native run before its first step with exactly the text
              given there: a known gap, never a pass, and a failure unless
              --allow-g4-known. A named program that is no longer refused so
              fails too: its entry must go
steps-known   a program that refusals.json names under steps_known: it fails
              with kind 5 at the same position and with the same messages on
              both engines, and every run gives exactly the two executions
              named there (interpreter, native: the V57 family, where native
              charges other steps around an index out of range). Otherwise
              equal in everything. Counted apart; a named program that runs
              otherwise, also equal now, fails: its entry must go
ordinary_unstable  names programs whose ordinary program gives another value at
              -O0 than at -O3 (an address comparison the language leaves
              open). Such a program is judged by its hand value instead, if
              the ordinary values are exactly the ones named there; others,
              or equal ones, fail: its entry must go. By hand only
no_reference_ruled  names programs whose ordinary program builds and prints a
              value that is no reference (Phase 7 ruling P7-LISTS: st_ptr_dead
              reads storage that has gone out of scope, so its compiled value
              proves nothing). Each entry gives the reason and the exact
              ordinary output at -O0 and -O3; the program is then judged as
              having no reference, and pinned under no_reference. Other ordinary
              output, or a hand value, fails: its entry must go. By hand only
engines-only  a program refusals.json names under engines_only: its ordinary
              program has undefined behaviour (an address difference outside
              one array), so it is never consulted; the set gives no hand
              value. Every run must complete with exactly the value named
              there and be equal in everything else. By hand only
interpreter-bug  a program refusals.json names under interpreter_bugs (the
              verifier's temporary class "known-interpreter-bug-payload-
              extract-constant-address", as R5 was): the interpreter fails
              exactly as pinned there, with kind 5; every native run
              completes with the hand value, which the ordinary program gives
              at -O0 and -O3, and the native runs are equal to each other,
              the native execution exactly as recorded there. Its steps and
              those of its copied sibling are printed for the final report.
              By hand only; a named program that runs otherwise fails
profile-ruled a program refusals.json names under profile_ruled (the verifier's
              ruling "gc_opt under G3", 2026-12-21, with ptr_array_of as the
              same pattern; temporary, on the owner's list): its library is
              ill-formed, every native run is refused before its first step and
              the interpreter fails after a few, each exactly as named there;
              the messages are equal up to their ends, which are exactly the
              named lines (the interpreter's "outside the procedural
              constant-execution profile" error and its notes, native's
              summary), per form of the program. Any other text or difference
              blocks; so does a named program that runs otherwise: its entry
              must go. By hand only
block         anything else, also a hand value that the ordinary program
              contradicts: that is a mistake in the set, and is named so

With --resident (Phase 5) the macro is called twice in one compile, with two
inputs, and only two runs are made, both with nothing saved: the interpreter,
and native with its library kept resident, so that the second call is a
resident hit. Every execution of both calls must be equal: exit code,
executions, messages, value and MIR; and the native run must compile and load
once per producer (a constant a macro needs can be one too), take every later
call from the resident library (resident hits = executions - loads), never retry, and its
trace must agree with itself (p6trace.resident_order, summary_agrees). The
hand-only lists are read as they are, for each call: steps_known's two
executions, engines_only's value, interpreter_bugs' failure and recorded native
line. A program rejected before any macro runs, alike on both engines, is
counted apart as no-execution. The baseline is neither compared nor written: the run without
--resident does that.

With --sweep only the programs of SWEPT run, and also at lower step limits, interpreter and native
with nothing saved: every limit that stops the macro in its first 40 steps
or just before and after its end, and eight spread between. Both must give the
same exit code, execution and messages at each. One limit cannot see an
engine that fails at the same place after other steps (finding G5-1).

refusals.json pins every program that is not complete, for both-fail with
the kind and position of the failure, so that none can stop testing
something unseen. Exit 1 on any block."""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import time
import types
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import artifacts as A  # noqa: E402
import p6trace as T  # noqa: E402
import project as P  # noqa: E402

# As in the verifier's vharness.py.
IMPORTS = "".join(f"import std.{m};\n" for m in ("memory", "string", "string_view", "vector", "optional"))
LIMIT = 1000000
SWEPT = ("v65_dflt/", "v67_dflt2/")  # T() of every kind, arrays of classes too


def load(files: list[Path]) -> dict[str, tuple[str, str, object]]:
    """set/name -> (declarations, body, hand value). The files only build a
    dictionary and pass it to vharness.main, which here keeps it."""
    programs = {}
    for f in files:
        got = []
        stub = types.ModuleType("vharness")
        stub.main = got.append
        sys.modules["vharness"] = stub
        exec(compile(f.read_text(), str(f), "exec"), {"__name__": "set"})
        assert len(got) == 1, f
        for name, program in got[0].items():
            programs[f"{f.stem}/{name}"] = program
    return programs


DECIMAL = """constexpr std::string p6_decimal(int value) {
  mut std::string text = std::string("value=");
  mut int64_t rest = int64_t(value);
  if (rest < 0i64) { text += "-"; rest = 0i64 - rest; }
  std::string_view digits = "0123456789";
  mut int64_t unit = 1i64;
  while (rest / unit >= 10i64) { unit *= 10i64; }
  while (unit > 0i64) { text.push_back(digits[uint64_t(rest / unit % 10i64)]); unit /= 10i64; }
  return text;
}
"""


TWICE = ('import "library.gti";\nint main() { std::string_view v = choose!({42}); std::string_view w = choose!({43});\n'
         '  return int(v.size() + w.size()); }\n')


def sources(pre: str, body: str, resident: bool = False) -> dict[str, str]:
    exported = re.sub(r"(?m)^(class|enum|constexpr)", r"export \1", pre)
    return {
        "rt.gti": f'{IMPORTS}import std.format;\n{pre}\nint helper() {{ {body} }}\n'
                  'int main() { std::println("{}", helper()); return 0; }\n',
        "library.gti": f"export module library;\nimport std.syntax;\n{IMPORTS}{exported}\n"
                       f"constexpr int helper() {{ {body} }}\n{DECIMAL}"
                       "export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {\n"
                       "  std::string text = p6_decimal(helper());\n"
                       "  return std::syntax::parse(std::syntax::string_literal(text.view(), "
                       "std::syntax::location(input, 1u64, 2u64)));\n}\n",
        "main.gti": TWICE if resident else
                    'import "library.gti";\nint main() { std::string_view v = choose!({42}); return int(v.size()); }\n',
    }


def value(mir: bytes) -> str | None:
    """The number the macro returned. MIR spells text in hexadecimal."""
    found = {bytes.fromhex(m.decode()).decode() for m in re.findall(b"value=".hex().encode() + rb"(?:[0-9a-f]{2})+", mir)}
    numbers = {f.removeprefix("value=") for f in found}
    if len(numbers) != 1:
        return None
    return numbers.pop()


def engines(log: str) -> list[str]:
    return sorted(set(re.findall(r"(?m)^macro-execution engine=(\w+)", log)))


def executions(log: str) -> list[str]:
    """Without the engine's name."""
    return [re.sub(r"^engine=\w+ ", "", e) for e in T.executions(log)]


UNSUPPORTED = "error[GTI-B0003]"  # the ordinary backend does not support the program yet


def located(messages: list[str]) -> list[str]:
    """The errors and notes with file, line and column, without directories."""
    return [re.sub(r"^\S*/", "", l) for l in messages if re.match(r"\S+:\d+:\d+: ", l)]


def failure(run: dict) -> list[str]:
    """How and where a run failed: steps, kind and position of the execution,
    if there was one, and every located message."""
    return run["executions"] + located(run["messages"])


def limits(offset: int, top: int) -> list[int]:
    """Step limits for a macro of top steps that starts after offset steps."""
    spread = {top * k // 8 for k in range(9)}
    return sorted(offset + b for b in {*range(min(top, 40) + 1), *range(max(0, top - 4), top + 2), *spread})


def before(log: str) -> int | None:
    """The steps a request spent before its macro ran, at LIMIT."""
    left = re.findall(r"(?m)^macro-request .*\bsteps=(\d+)", log)
    return LIMIT - int(left[0]) if len(left) == 1 else None


def pins(report: dict[str, dict]) -> dict:
    """What must stay as the baseline has it, whatever native does: every
    program that shows less than an equal, confirmed value."""
    def of(verdict: str) -> list[tuple[str, dict]]:
        return [(n, r) for n, r in sorted(report.items()) if r.get("kind") == verdict]
    return {"interpreter_fails": {n: failure(r["runs"]["interpreter"]) for n, r in of("both-fail")},
            "no_value": {n: failure(r["runs"]["interpreter"]) for n, r in of("no-value")},
            "no_reference": {n: [r["runs"]["interpreter"]["value"]] + [
                " ".join(re.findall(r"error\[[\w-]+\]", v)) or v for v in r["ordinary"]] for n, r in of("no-reference")},
            "no_ordinary_program": sorted(n for n, r in of("complete") if any(UNSUPPORTED in v for v in r["ordinary"]))}


REFUSED = ["steps=0 failure=1 function=0 block=0 instruction=0"]
# What a no_reference_ruled program's ordinary output becomes: never a number, never UNSUPPORTED.
NO_REFERENCE_RULED = "ruled: not a reference (no_reference_ruled)"


def only_g4(known: list[str], runs: dict[str, dict]) -> bool:
    """Every native run was refused before its first step, with exactly the
    messages pinned for this program."""
    return all(r["rc"] and r["executions"] == REFUSED and located(r["messages"]) == known
               for n, r in runs.items() if n != "interpreter")


def judge(known: list[str] | None, hand: str | None, ordinary: list[str], runs: dict[str, dict],
          steps: list[str] | None = None, unstable: list[str] | None = None, value: str | None = None,
          bug: dict | None = None) -> tuple[str, list[str], str]:
    """(verdict, what is wrong, what the interpreter's run is by itself:
    complete, no-reference, no-value or both-fail)."""
    if bug is not None:
        return judge_bug(hand, ordinary, runs, bug)
    i, why = runs["interpreter"], []
    pinned = steps is not None and i["executions"] == steps[:1] and " failure=5 " in f" {steps[0]} " \
        and all(r["executions"] == steps[1:] for m, r in runs.items() if m != "interpreter") \
        and position(steps[0]) == position(steps[1])
    ended = bool(i["executions"]) and " failure=0 " in f" {i['executions'][0]} "
    for mode, r in runs.items():
        if mode == "interpreter":
            continue
        for what in ("rc", "executions", "messages", "value"):
            if r[what] != i[what] and not (pinned and what == "executions"):
                why.append(f"{mode}: {what}: {A.unlike(r[what], i[what])}")
    # Which engine ran. A replay runs none; it repeats what an execution by
    # the native engine left (A.expected checks that it did replay). Failures
    # are not saved, so their "replay" executes again.
    if set(i["engines"]) - {"interpreter"} or (i["executions"] and not i["engines"]):
        why.append(f"interpreter: ran {i['engines']}")
    for mode in ("native", "cold", "library", "replay"):
        r = runs[mode]
        if set(r["engines"]) - {"aot"} or (r["executions"] and not r["engines"]):
            why.append(f"{mode}: ran {r['engines']}, not aot alone")
        if ended and mode != "replay" and r["rc"] == 0 and not r["counts"]["executed"]:
            why.append(f"{mode}: no native execution: {r['counts']}")
    kind = "both-fail" if not ended else "no-value" if i["rc"] else "complete"
    number = ordinary[0] if ordinary[0] == ordinary[1] and re.fullmatch(r"-?\d+", ordinary[0]) else None
    if value is not None:
        if hand is not None:
            why.append(f"engines_only names it, but the set gives it the hand value {hand}: its entry must go")
        if i["value"] != value:
            why.append(f"engines_only names it with the value {value}, but it gives {i['value']}")
        ordinary, number, hand = [UNSUPPORTED, UNSUPPORTED], None, value  # the ordinary program is never consulted
    if unstable is not None:
        if ordinary != unstable or hand is None:
            why.append(f"ordinary_unstable names it with {unstable}, but the ordinary program gives {ordinary}"
                       + ("" if hand is not None else " and it has no hand value") + ": its entry must go")
        ordinary = [UNSUPPORTED, UNSUPPORTED]  # judged by the hand value below, never by these
    if number is not None and hand is not None and hand != number:
        why.append(f"the set is wrong: its hand value is {hand}, the ordinary program's {number}")
    if kind == "complete":
        if i["value"] is None:
            why.append("the program has no value")
        elif number is not None:
            if i["value"] != number:
                why.append(f"the value is {i['value']}, the ordinary program's {number}")
        elif hand is None:
            kind = "no-reference"
        elif not all(UNSUPPORTED in v for v in ordinary):
            why.append(f"ordinary program: {ordinary}, not {hand}")
        elif i["value"] != hand:
            why.append(f"the value is {i['value']}, the hand value {hand}")
    if ended and not (A.expected("libraries", runs["library"]["counts"], True)
                      and A.expected("warm", runs["replay"]["counts"], True)):
        why.append(f"did not load, or did not replay: {runs['library']['counts']} {runs['replay']['counts']}")
    if value is not None and kind == "complete" and not why:
        return "engines-only", why, "engines-only"
    if steps is not None:
        if not pinned:
            why.append(f"steps_known names it with {steps}, but it runs {i['executions']} and natively "
                       f"{runs['native']['executions']}: its entry must go, or something else changed")
        elif not why:
            return "steps-known", why, kind
    if known is not None:
        if why and only_g4(known, runs):
            return "g4-known", why, kind
        why.append("g4_known names it, but it is not refused as it says there: "
                   + ("it passes now, remove its entry" if not why else "see the other findings"))
    if any(re.search(r"internal compiler|invalid procedural", l, re.I) for r in runs.values() for l in r["messages"]):
        why.append("an internal error")
    return "block" if why else kind, why, kind


NATIVE = ("native", "cold", "library", "replay")


def judge_bug(hand: str | None, ordinary: list[str], runs: dict[str, dict], bug: dict) -> tuple[str, list[str], str]:
    """A named row of the interpreter-bug class: the conditions of the
    verifier's ruling, each one checked."""
    i, n, why = runs["interpreter"], runs["native"], []
    if failure(i) != bug["interpreter"] or not i["executions"] or " failure=5 " not in f" {i['executions'][0]} ":
        why.append(f"interpreter: not the pinned failure: {A.unlike(failure(i), bug['interpreter'])}")
    if hand is None or ordinary != [hand, hand]:
        why.append(f"hand value {hand}, ordinary program {ordinary}: they must be one value")
    for mode in NATIVE:
        r = runs[mode]
        if r["rc"] != 0 or r["value"] != hand:
            why.append(f"{mode}: exit code {r['rc']}, value {r['value']}, not {hand}")
        if set(r["engines"]) - {"aot"} or (r["executions"] and not r["engines"]):
            why.append(f"{mode}: ran {r['engines']}, not aot alone")
        for what in ("rc", "executions", "messages", "value", "mir"):
            if r[what] != n[what]:
                why.append(f"{mode}: {what}: {A.unlike(r[what], n[what])}")
        if mode != "replay" and not r["counts"]["executed"]:
            why.append(f"{mode}: no native execution: {r['counts']}")
    if not (A.expected("libraries", runs["library"]["counts"], True) and A.expected("warm", runs["replay"]["counts"], True)):
        why.append(f"did not load, or did not replay: {runs['library']['counts']} {runs['replay']['counts']}")
    if n["executions"] != [bug["native"]]:
        why.append(f"native: executions {n['executions']}, not the recorded {bug['native']}")
    if any(re.search(r"internal compiler|invalid procedural", l, re.I) for r in runs.values() for l in r["messages"]):
        why.append("an internal error")
    return ("block" if why else "interpreter-bug"), why, "interpreter-bug"


def plain(messages: list[str]) -> list[str]:
    """Messages without the directories of their files."""
    return [re.sub(r"^\S*/", "", l) for l in messages]


def judge_ruled(runs: dict[str, dict], ruled: dict, form: str, calls: int = 1) -> list[str]:
    """What breaks a profile_ruled row (see profile-ruled above); form is
    "one" or "resident", the program's two forms."""
    i, why = runs["interpreter"], []
    head = plain(i["messages"])
    tail_i, tail_n = ruled["interpreter_tail"][form], ruled["native_tail"][form]
    if i["executions"] != [ruled["interpreter"]] * calls or head[len(head) - len(tail_i):] != tail_i or not i["rc"]:
        why.append(f"interpreter: not as profile_ruled names it: {i['executions']} {A.unlike(head[-len(tail_i):], tail_i)}")
    head = head[:len(head) - len(tail_i)]
    for mode, r in runs.items():
        if mode == "interpreter":
            continue
        got = plain(r["messages"])
        if r["executions"] != [ruled["native"]] * calls or got != head + tail_n or r["rc"] != i["rc"]:
            why.append(f"{mode}: not as profile_ruled names it: exit {r['rc']}, {r['executions']}, "
                       f"{A.unlike(got, head + tail_n)}")
        if r["value"] is not None or set(r["engines"]) - {"aot"}:
            why.append(f"{mode}: value {r['value']}, engines {r['engines']}")
    if any(re.search(r"internal compiler|invalid procedural", l, re.I) for r in runs.values() for l in r["messages"]):
        why.append("an internal error")
    return [w + ": its entry must go, or something else changed" for w in why]


def position(execution: str) -> str:
    """failure, function, block and instruction of one execution line."""
    return execution.split(" ", 1)[1] if " " in execution else ""


def one(gti: Path, where: Path, program: tuple, known: list[str] | None, sweep: bool, steps: list[str] | None = None,
        unstable: list[str] | None = None, alike: str | None = None, bug: dict | None = None,
        ruled: dict | None = None, no_reference: dict | None = None) -> dict:
    pre, body, want = program
    ns = P.new_namespace("refusals-" + where.name)
    pr = P.Project(gti, where, sources(pre, body), ns)

    def compile(steps: int, **env) -> subprocess.CompletedProcess:
        return subprocess.run([str(gti), "main.gti", "--emit-mir", "-o", "out.mir", "--constexpr-steps", str(steps),
                               "--progress=never", "--color=never"], cwd=where, env=pr.env(**env), stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=300)

    try:
        ordinary = []
        for o in ("-O0", "-O3"):
            p = subprocess.run([str(gti), "rt.gti", o, "-o", "rt" + o], cwd=where, env=pr.env(), capture_output=True,
                               text=True, timeout=300)
            ordinary.append(f"does not build: {T.diagnostics(p.stderr)[:1]}" if p.returncode else subprocess.run(
                ["./rt" + o], cwd=where, capture_output=True, text=True, timeout=30).stdout.strip())
        ruled_out = []  # no_reference_ruled: the ordinary output is not a reference
        if no_reference is not None:
            if ordinary != no_reference["ordinary"] or want != -1:
                ruled_out.append(f"no_reference_ruled names it with {no_reference['ordinary']} and no hand value, but the "
                                 f"ordinary program gives {ordinary} and the hand value is {want}: its entry must go")
            ordinary = [NO_REFERENCE_RULED, NO_REFERENCE_RULED]
        runs = {}
        interpreter = {"GTI_MACRO_ENGINE": "interpreter", "GTI_MACRO_DISABLE_CACHE": "1", "GTI_MACRO_DISABLE_REPLAY": "1"}
        for name, env in (("interpreter", interpreter), ("native", {"GTI_MACRO_DISABLE_CACHE": "1"}), ("cold", {}),
                          ("library", {"GTI_MACRO_DISABLE_REPLAY": "1"}), ("replay", {})):
            p = compile(LIMIT, **env)
            (where / f"{name}.log").write_text(p.stdout)
            mir = b""
            if (where / "out.mir").exists():
                mir = (where / "out.mir").rename(where / f"{name}.mir").read_bytes()
            runs[name] = {"rc": p.returncode, "executions": executions(p.stdout), "messages": A.messages(p.stdout),
                          "engines": engines(p.stdout), "value": value(mir), "mir": P.hashlib.sha256(mir).hexdigest(),
                          "counts": T.counts(p.stdout)}
        # The sets write -1 where they give no hand value.
        if ruled is not None:
            why = judge_ruled(runs, ruled, "one")
            verdict, kind = ("block" if why else "profile-ruled"), "both-fail"
        else:
            verdict, why, kind = judge(known, None if want == -1 else str(want), ordinary, runs, steps, unstable, alike, bug)
        if ruled_out:
            verdict, why = "block", ruled_out + why
        compared = [r for m, r in runs.items() if m in NATIVE or verdict != "interpreter-bug"]  # its interpreter fails
        if verdict not in ("block", "g4-known") and len({r["mir"] for r in compared}) > 1:
            verdict, why = "block", ["the MIR differs"]
        if verdict not in ("block", "g4-known"):  # a megabyte each, and the same
            for name in runs:
                (where / f"{name}.mir").unlink(missing_ok=True)
        swept = 0
        ran = runs["interpreter"]["executions"]
        if sweep and ran and verdict not in ("block", "g4-known"):
            offset = before((where / "interpreter.log").read_text())
            top = int(re.match(r"steps=(\d+)", ran[0])[1])
            if offset is None or len(ran) != 1:
                verdict, why = "block", ["cannot place the step limits: not exactly one request"]
            else:
                for limit in limits(offset, top):
                    a, b = ((p.returncode, executions(p.stdout), A.messages(p.stdout)) for p in (
                        compile(limit, **interpreter), compile(limit, GTI_MACRO_DISABLE_CACHE="1")))
                    swept += 1
                    if a != b:
                        verdict = "block"
                        what = next(n for n, x, y in zip(("rc", "executions", "messages"), a, b) if x != y)
                        why.append(f"step limit {limit}: {what}: {A.unlike(b[('rc', 'executions', 'messages').index(what)], a[('rc', 'executions', 'messages').index(what)])}")
        return {"verdict": verdict, "why": why, "swept": swept, "kind": kind, "hand": want, "ordinary": ordinary, "runs": runs}
    finally:
        P.retire_mine()


def one_resident(gti: Path, where: Path, program: tuple, known: list[str] | None, steps: list[str] | None,
                 alike: str | None, bug: dict | None, ruled: dict | None = None) -> dict:
    """Both calls of one compile, by the interpreter and by native with a
    resident library (see --resident above)."""
    pre, body, want = program
    ns = P.new_namespace("resident-" + where.name)
    pr = P.Project(gti, where, sources(pre, body, resident=True), ns)
    off = {"GTI_MACRO_DISABLE_CACHE": "1", "GTI_MACRO_DISABLE_REPLAY": "1", "GTI_MACRO_RESIDENT_IDLE": "0"}
    try:
        runs, logs = {}, {}
        for name, env in (("interpreter", {"GTI_MACRO_ENGINE": "interpreter", **off}), ("resident", off)):
            p = subprocess.run([str(gti), "main.gti", "--emit-mir", "-o", "out.mir", "--constexpr-steps", str(LIMIT),
                                "--progress=never", "--color=never"], cwd=where, env=pr.env(**env), stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, text=True, timeout=300)
            (where / f"{name}.log").write_text(p.stdout)
            logs[name] = p.stdout
            mir = (where / "out.mir").rename(where / f"{name}.mir").read_bytes() if (where / "out.mir").exists() else b""
            runs[name] = {"rc": p.returncode, "executions": executions(p.stdout), "messages": A.messages(p.stdout),
                          "engines": engines(p.stdout), "value": value(mir), "mir": P.hashlib.sha256(mir).hexdigest(),
                          "counts": T.counts(p.stdout)}
        i, n, why = runs["interpreter"], runs["resident"], []
        hand = None if want == -1 else str(want)
        if ruled is not None:
            why = judge_ruled(runs, ruled, "resident", 2)
            return {"verdict": "block" if why else "profile-ruled", "why": why, "hand": want, "runs": runs}
        if known is not None:
            why.append("g4_known names it: a known refusal is never a pass of the resident run")
        if bug is not None:  # the interpreter fails as pinned; native completes, each call as recorded
            if not i["executions"] or set(i["executions"]) != {bug["interpreter"][0]}:
                why.append(f"interpreter: not the pinned failure {bug['interpreter'][0]}: {i['executions']}")
            if n["rc"] != 0 or n["value"] != hand or n["executions"] != [bug["native"]] * 2:
                why.append(f"resident: exit code {n['rc']}, value {n['value']}, executions {n['executions']}, "
                           f"not {hand} and twice the recorded {bug['native']}")
        else:
            pinned = steps is not None and i["executions"] and n["executions"] \
                and set(i["executions"]) == {steps[0]} and set(n["executions"]) == {steps[1]} \
                and len(i["executions"]) == len(n["executions"])
            if steps is not None and not pinned:
                why.append(f"steps_known names it with {steps}, but it runs {i['executions']} and natively "
                           f"{n['executions']}: its entry must go, or something else changed")
            for what in ("rc", "executions", "messages", "value", "mir"):
                if n[what] != i[what] and not (pinned and what == "executions"):
                    why.append(f"resident: {what}: {A.unlike(n[what], i[what])}")
            if alike is not None and i["value"] != alike:
                why.append(f"engines_only names it with the value {alike}, but it gives {i['value']}")
        if set(i["engines"]) - {"interpreter"} or (i["executions"] and not i["engines"]):
            why.append(f"interpreter: ran {i['engines']}")
        if set(n["engines"]) - {"aot"} or (n["executions"] and not n["engines"]):
            why.append(f"resident: ran {n['engines']}, not aot alone")
        c, log = n["counts"], logs["resident"]
        if c["executed"]:
            if not T.resident(log):
                why.append("resident: no resident counts in the trace")
            elif not (1 <= c["compiled"] == c["loaded"] <= c["executed"] // 2) or c["retries"] \
                    or c["resident"] != c["executed"] - c["loaded"]:
                why.append(f"resident: not one compilation and load per producer, then resident hits: {c}")
            why += [f"resident: {x}" for x in T.resident_order(log) + T.summary_agrees(log)]
        if len(n["executions"]) == 1 or len(i["executions"]) == 1:
            why.append(f"one execution only: {i['executions']} {n['executions']}")
        if any(re.search(r"internal compiler|invalid procedural", l, re.I) for r in runs.values() for l in r["messages"]):
            why.append("an internal error")
        # Rejected before any macro ran, alike on both engines: nothing resident to see.
        verdict = "block" if why else "resident-equal" if n["executions"] else "no-execution"
        if not why:
            for name in runs:
                (where / f"{name}.mir").unlink(missing_ok=True)
        return {"verdict": verdict, "why": why, "hand": want, "runs": runs}
    finally:
        P.retire_mine()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("gti", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--sets", type=Path, nargs="+", required=True)
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--only", nargs="*")
    ap.add_argument("--sweep", action="store_true")
    ap.add_argument("--resident", action="store_true", help="each macro twice in one compile, the second a resident hit")
    ap.add_argument("--allow-g4-known", action="store_true", help="for candidates only: never the final product")
    ap.add_argument("--baseline", type=Path, default=Path(__file__).with_name("refusals.json"))
    ap.add_argument("--write-baseline", type=Path)
    a = ap.parse_args()
    if a.resident and (a.sweep or a.write_baseline):
        ap.error("--resident neither sweeps nor writes a baseline")
    gti, out, start = a.gti.resolve(), a.out.resolve(), time.monotonic()
    base = json.loads(a.baseline.read_text())
    digests = {f.name: P.sha(f) for f in a.sets}
    for name, d in digests.items():
        print(f"{name} {d}")
    if digests != base["sets"] and not a.write_baseline:
        print(f"BLOCK: not the named sets: {A.unlike(sorted(digests.items()), sorted(base['sets'].items()))}")
        return 2
    out.mkdir(parents=True)
    programs = load(a.sets)
    names = [n for n in programs if (not a.only or n in a.only) and (not a.sweep or n.startswith(SWEPT))]
    a.only = a.only or a.sweep  # the baseline is the whole run's
    known = base["g4_known"]
    watch = P.Watch()

    def run(name: str) -> tuple[str, dict]:
        try:
            if a.resident:
                return name, one_resident(gti, out / name, programs[name], known.get(name), base["steps_known"].get(name),
                                          base["engines_only"].get(name), base["interpreter_bugs"].get(name),
                                          base["profile_ruled"].get(name))
            return name, one(gti, out / name, programs[name], known.get(name), a.sweep, base.get("steps_known", {}).get(name),
                                 base.get("ordinary_unstable", {}).get(name), base.get("engines_only", {}).get(name),
                                 base.get("interpreter_bugs", {}).get(name), base["profile_ruled"].get(name),
                                 base.get("no_reference_ruled", {}).get(name))
        except Exception as e:  # noqa: BLE001 - one program must not hide the others
            return name, {"verdict": "block", "why": [f"{type(e).__name__}: {e}"]}

    with ThreadPoolExecutor(a.jobs) as ex:
        report = dict(ex.map(run, names))
    counts = {}
    for n, r in report.items():
        counts[r["verdict"]] = counts.get(r["verdict"], 0) + 1
        if r["verdict"] == "g4-known":
            print(f"G4 KNOWN {n}")
        elif r["why"]:
            print(f"BLOCK {n}: {'; '.join(r['why'])[:700]}")
    bad = counts.get("block", 0) + (0 if a.allow_g4_known else counts.get("g4-known", 0))
    # Never written from a run: a refusal enters g4_known by hand only.
    now = {"sets": digests, "call_places": base["call_places"], **pins(report), "g4_known": known,
           "steps_known": base["steps_known"], "ordinary_unstable": base["ordinary_unstable"],
           "engines_only": base["engines_only"], "interpreter_bugs": base["interpreter_bugs"],
           "profile_ruled": base["profile_ruled"], "no_reference_ruled": base.get("no_reference_ruled", {})}  # by hand only too
    for n, b in base["interpreter_bugs"].items():  # condition 4 of the ruling: for the final report
        if n in report:
            mode = "resident" if a.resident else "native"
            got = report[n].get("runs", {}).get(mode, {}).get("executions")
            other = report.get(b.get("sibling") or "", {}).get("runs", {}).get(mode, {}).get("executions")
            print(f"INTERPRETER BUG {n}: native {got}; copied sibling {b.get('sibling')}: {other}")
    if not a.resident:  # the resident run judges them by their pins too, within resident-equal
        print(f"steps known: {sum(r['verdict'] == 'steps-known' for r in report.values())} of {len(base['steps_known'])} named")
    for hand in ("steps_known", "ordinary_unstable", "engines_only", "interpreter_bugs", "profile_ruled",
                 "no_reference_ruled"):  # no dead exception
        if not a.only and base.get(hand, {}).keys() - programs.keys():
            bad += 1
            print(f"BLOCK: {hand} names programs no set has: {sorted(base[hand].keys() - programs.keys())}")
    if not a.only and known.keys() - programs.keys():
        bad += 1
        print(f"BLOCK: g4_known names programs no set has: {sorted(known.keys() - programs.keys())}")
    if a.resident:
        hits = sum(r.get("runs", {}).get("resident", {}).get("counts", {}).get("resident", 0) for r in report.values())
        print(f"resident hits: {hits} in {len(names)} programs")
        bad += hits == 0
    elif a.write_baseline:
        a.write_baseline.write_text(json.dumps(now, indent=1) + "\n")
    elif not a.only and not a.resident:
        for k in base.keys() | now.keys():
            if base.get(k) != now.get(k):
                bad += 1
                as_list = lambda v: [f"{x}: {v[x]}" for x in v] if isinstance(v, dict) else list(v)  # noqa: E731
                print(f"BLOCK: {k} is not the baseline's: {A.unlike(as_list(now.get(k, [])), as_list(base.get(k, [])))}")
    w = watch.finish()
    bad += w["default_changed"] or bool(w["not_moved"])
    (out / "report.json").write_text(json.dumps({"gti_sha256": P.sha(gti), "platform": sys.platform, "sets": digests,
                                                 "counts": counts, "report": report, **w}, indent=1))
    if a.sweep:
        swept = sum(bool(r.get("swept")) for r in report.values())
        bad += not swept
        print(f"step limits: {sum(r.get('swept', 0) for r in report.values())} in {swept} programs")
    print(f"refusals: {len(names)} of {len(programs)} programs, {counts}, {time.monotonic() - start:.0f}s at "
          f"{a.jobs} jobs: {'BLOCKS' if bad else 'clean'}"
          + (f", but {counts['g4-known']} G4 KNOWN REFUSALS" if "g4-known" in counts else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
