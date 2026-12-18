#!/usr/bin/env python3
"""GTI_TRACE_MACRO_STEPS replays every step budget from one traced run.

For each program, one run at the default budget records every constant
evaluation's step charges. At every --constexpr-steps budget from 1 until the
program compiles, each evaluation that runs reports its own step limit L on
its begin line (the request's budget less what semantics spent before it).
The tuple derived from the record at L (the first charge with
before + amount > L, or the record's end tuple when none overruns) must equal
the tuple the evaluation really reports, and the text of the derived
message id must be the primary diagnostic the run prints. Tracing must change
no diagnostic, output or exit status at any budget, and charges no step
itself.
"""

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

BEGIN = re.compile(r"^macro-step-begin eval=(\d+) name=(\S+) limit=(\d+)$")
STEP = re.compile(
    r"^macro-step eval=(\d+)(?: request=\d+)? before=(\d+) amount=(\d+) "
    r"steps=(\d+) failure=(\d+) message=([a-z-]+) function=(\d+) "
    r"block=(\d+) instruction=(\d+)$")
END = re.compile(
    r"^macro-step-end eval=(\d+) steps=(\d+) failure=(\d+) "
    r"message=([a-z-]+) function=(\d+) block=(\d+) instruction=(\d+)$")
ERROR = re.compile(r"error\[GTI-[A-Z]\d+\]: (.*)$")
BOUNDED = "exceeded the compiler's bounded evaluation limit."
GENERIC = "could not be evaluated during compilation."
PROFILE = "This constexpr call requires the verified MIR execution profile. "
UNSUPPORTED = (1, 2)
RESOURCE_LIMIT = 4


def message_table():
    """The evaluator's message ids and texts, read from its one table."""
    source = (Path(__file__).resolve().parent.parent / "src" / "compiler" /
              "mir_constant_evaluator.cpp").read_text()
    body = source.split("kTraceMessages[] = {", 1)[1].split("};", 1)[0]
    table = {}
    for m in re.finditer(r'\{(?:TraceMessage::\w+,\s*)?"([a-z-]+)",\s*((?:"[^"]*"\s*)+)\}', body):
        table[m[1]] = "".join(re.findall(r'"([^"]*)"', m[2]))
    assert {"bounded-limit", "mir-steps", "procedural-steps"} <= set(table)
    return table


MESSAGES = message_table()


def field(value):
    return value if value[0].isalpha() else int(value)

# A nested call fails inside the callee at small budgets; a fixed array's
# default value is one bulk charge of its length; a by-value record argument
# and a method receiver are checked on entry to their calls.
CONSTANT = """
constexpr int inner(int n) {
  mut int total = 0;
  mut int i = 0;
  while (i < n) {
    total = total + i;
    i = i + 1;
  }
  return total;
}
struct Pair {
  int left;
  int right;
  constexpr Pair(int l, int r) : left(l), right(r) {}
  constexpr int sum() { return left + right; }
};
constexpr int paired(Pair pair) { return pair.sum(); }
constexpr int outer() {
  mut int[24] cells = {};
  cells[3] = inner(6);
  cells[4] = paired(Pair(2, 4));
  return cells[3] + inner(2) + cells[4] - 6;
}
static_assert(outer() == 16);
int main() { return 0; }
"""

# A procedural request: helper calls, syntax operations that charge their
# own work in bulk, raw-pointer formation and arithmetic, whose charges the
# executing instruction reports as its own step limit, destruction of a
# payload that owns cleanup, and a sealed result.
MACRO_MAIN = """import "library.gti";
int main() { return pick!({1 + 2 + 3 + 4}) - 10; }
"""
MACRO_LIBRARY = """export module library;
import std.syntax;
constexpr std::syntax::tokens middle(std::syntax::tokens input) {
  return std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64);
}
constexpr bool nonempty(std::syntax::tokens body) {
  return std::syntax::size(body) > 0u64;
}
class Tidy {
public:
  mut int x = 1;
  constexpr Tidy() {}
  ~Tidy() { this.x = 0; }
};
enum Kept { none, pair(Tidy first, Tidy second) };
constexpr int tidy() {
  Kept kept = Kept::pair(Tidy(), Tidy());
  return 1;
}
class Row {
public:
  mut int[3] values = {1, 2, 3};
  constexpr Row() {}
};
constexpr int second() {
  unsafe {
    mut int[3] values = {1, 2, 3};
    mut int* at = &values[0];
    at = at + 1;
    mut Row row{};
    int* field = &row.values[1];
    return *at + *field - 2;
  }
}
export #macro(proc) std::syntax::expr pick(std::syntax::tokens input) {
  auto body = middle(input);
  if (!nonempty(body) || second() != 2 || tidy() != 1) {
    return std::syntax::fail(std::syntax::location(input, 0u64, 1u64),
                             "empty input");
  }
  return std::syntax::parse(body);
}
"""

# A request that always fails: a write through a pointer into a released
# allocation is outside the procedural profile, and the address of an element
# of a field array taken in a scope that has ended is read after it.
RELEASED_MAIN = """import "library.gti";
int main() { return released!({0}); }
"""
ENDED_MAIN = """import "library.gti";
int main() { return ended!({0}); }
"""
RELEASED_LIBRARY = """export module library;
import std.syntax;
import std.memory;
class Cell {
public:
  mut int a = 1;
  mut int z = 2;
  constexpr Cell() {}
};
class Item {
public:
  mut int b = 2;
  constexpr Item() {}
};
class Shelf {
public:
  mut int h = 1;
  mut Item[3] items = {Item(), Item(), Item()};
  constexpr Shelf() {}
};
constexpr int read_ended() {
  unsafe {
    mut Item kept{};
    mut Item* p = &kept;
    if (kept.b == 2) {
      mut Shelf shelf{};
      p = &shelf.items[1];
    }
    return p[0].b;
  }
}
constexpr int write_released() {
  mut std::unique_ptr<Cell> owner = std::make_unique<Cell>();
  mut Cell* p = &*owner;
  owner.reset();
  unsafe {
    p->z = 9;
    return p->z;
  }
}
export #macro(proc) std::syntax::expr ended(std::syntax::tokens input) {
  auto value = read_ended();
  return std::syntax::parse(input);
}
export #macro(proc) std::syntax::expr released(std::syntax::tokens input) {
  auto value = write_released();
  return std::syntax::parse(input);
}
"""


def run(gti, entry, workdir, budget, trace):
    env = dict(os.environ)
    env.pop("GTI_TRACE_MACRO_STEPS", None)
    if trace:
        env["GTI_TRACE_MACRO_STEPS"] = "1"
    command = [gti, "--color=never", "--progress", "never", str(entry), "-o",
               str(workdir / "program")]
    if budget is not None:
        command += ["--constexpr-steps", str(budget)]
    result = subprocess.run(command, cwd=workdir, env=env, capture_output=True,
                            text=True, timeout=300)
    return result


def split(stderr):
    """Returns the stderr without trace lines, and the evaluations traced."""
    plain, evaluations, current = [], [], None
    for line in stderr.splitlines():
        if m := BEGIN.match(line):
            current = {"name": m[2], "limit": int(m[3]), "steps": [],
                       "end": None, "eval": int(m[1])}
            evaluations.append(current)
        elif m := STEP.match(line):
            assert current is not None and int(m[1]) == current["eval"], line
            current["steps"].append(tuple(field(x) for x in m.groups()[1:]))
        elif m := END.match(line):
            assert current is not None and int(m[1]) == current["eval"], line
            current["end"] = tuple(field(x) for x in m.groups()[1:])
            current = None
        elif line.startswith("macro-step"):
            raise AssertionError(f"malformed trace line: {line}")
        else:
            plain.append(line)
    assert current is None, "an evaluation's trace has no end line"
    return "\n".join(plain), evaluations


def keyed(evaluations):
    """Identifies each evaluation by its entry and its occurrence."""
    seen, result = {}, {}
    for evaluation in evaluations:
        count = seen.get(evaluation["name"], 0)
        seen[evaluation["name"]] = count + 1
        result[(evaluation["name"], count)] = evaluation
    return result


def overrun(evaluation, budget):
    for step in evaluation["steps"]:
        if step[0] + step[1] > budget:
            return step
    return None


def derive(evaluation, budget):
    step = overrun(evaluation, budget)
    return step[2:] if step else evaluation["end"]


def check_text(name, budget, procedural, stderr, end):
    """The derived message is the run's primary diagnostic."""
    errors = [m[1] for line in stderr.splitlines()
              if (m := ERROR.search(line))]
    if end[1] == 0:
        return
    assert errors, (name, budget, end)
    primary, message = errors[0], end[2]
    text = MESSAGES[message]
    if procedural and text:
        # A procedural macro prints the evaluator's detail as its message,
        # after the profile requirement for an unsupported operation.
        if end[1] in UNSUPPORTED:
            text = PROFILE + text
        assert primary == text, (name, budget, message, primary)
    elif procedural and end[1] != RESOURCE_LIMIT:
        # A macro failure with no detail names its failure generically.
        assert primary.endswith(GENERIC), (name, budget, message, primary)
    else:
        # Other constant contexts, and a macro's step-limit failure with no
        # detail, print their own bounded-limit text.
        assert end[1] == RESOURCE_LIMIT, (name, budget, end)
        assert BOUNDED in primary, (name, budget, message, primary)


def check(gti, name, files, workdir, entry_name, shapes, messages):
    for path, text in files.items():
        (workdir / path).write_text(text)
    entry = workdir / entry_name
    reference = run(gti, entry, workdir, None, True)
    _, recorded = split(reference.stderr)
    recorded = keyed(recorded)
    assert recorded, f"{name}: no evaluation was traced"
    for evaluation in recorded.values():
        last = evaluation["steps"][-1]
        assert evaluation["end"][0] <= evaluation["limit"], name
        # Steps count from zero and every charge starts where the last ended.
        assert evaluation["steps"][0][0] == 0, name
        for previous, following in zip(evaluation["steps"],
                                       evaluation["steps"][1:]):
            assert following[0] == previous[0] + previous[1], (name, previous)
        assert evaluation["end"][0] == last[0] + last[1] or \
            evaluation["end"][1] != 0, name
    total = max(e["steps"][-1][0] + e["steps"][-1][1]
                for e in recorded.values())
    failing, limits, seen, said = set(), set(), set(), set()
    budget, passed, beyond = 0, 0, 0
    # Past the first budget that compiles, or that leaves every evaluation
    # more steps than it takes, a few more must agree as well.
    while passed < 3 and beyond < 3:
        budget += 1
        assert budget < 100000, name
        plain = run(gti, entry, workdir, budget, False)
        traced = run(gti, entry, workdir, budget, True)
        traced_plain, observed = split(traced.stderr)
        assert plain.returncode == traced.returncode, (name, budget)
        assert plain.stdout == traced.stdout, (name, budget)
        assert plain.stderr.rstrip("\n") == traced_plain.rstrip("\n"), \
            (name, budget, plain.stderr, traced_plain)
        if traced.returncode == 0:
            passed += 1
        elif observed and all(e["limit"] > total for e in observed):
            beyond += 1
        for key, evaluation in keyed(observed).items():
            assert key in recorded, (name, budget, key)
            limit = evaluation["limit"]
            limits.add(limit)
            expected = derive(recorded[key], limit)
            actual = evaluation["end"]
            assert actual == expected, (name, budget, key, expected, actual)
            check_text(name, budget, name != "constant", traced_plain, actual)
            if actual[1] != 0:
                failing.add(limit)
                step = overrun(recorded[key], limit)
                if step is None:
                    # The evaluation fails on its own, past its last charge.
                    said.add(actual[2])
                    continue
                root = int(key[0].split(":")[1])
                if step[1] > 1:
                    seen.add("bulk")
                if step[5] not in (0, root):
                    seen.add("nested")
                said.add(step[4])
                if step[3] != 4:
                    seen.add("other failure")
            # The charges made up to this limit's failure match the record.
            prefix = [step for step in recorded[key]["steps"]
                      if step[0] + step[1] <= limit]
            prefix += [step for step in recorded[key]["steps"]
                       if step[0] <= limit < step[0] + step[1]][:1]
            traced = evaluation["steps"]
            assert traced[:len(prefix)] == prefix, (name, budget)
            # A caller may set a failed charge aside; the charge that then
            # reports the limit also adds nothing and overruns it again.
            for step in traced[len(prefix):]:
                assert prefix and step[0] == prefix[-1][0], (name, budget)
                assert step[0] + step[1] > limit, (name, budget)
    # Every limit up to the last step was replayed, and failed.
    assert set(range(0, total)) <= failing, (name, total, sorted(failing))
    assert any(limit >= total for limit in limits), name
    assert shapes <= seen, (name, shapes, seen)
    assert messages <= said, (name, messages, said)
    print(f"{name}: {budget} budgets, limits {min(limits)}..{max(limits)}, "
          f"{len(failing)} failing, {len(recorded)} evaluations, "
          f"messages {' '.join(sorted(said))}")


def main():
    gti = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as directory:
        workdir = Path(directory) / "constant"
        workdir.mkdir()
        check(gti, "constant", {"main.gti": CONSTANT}, workdir, "main.gti",
              {"bulk", "nested"},
              {"bounded-limit", "mir-steps", "argument-exact",
               "receiver-exact"})
        workdir = Path(directory) / "macro"
        workdir.mkdir()
        check(gti, "macro", {"main.gti": MACRO_MAIN,
                             "library.gti": MACRO_LIBRARY}, workdir,
              "main.gti", {"nested", "other failure"},
              {"mir-steps", "procedural-steps", "argument-exact",
               "intrinsic-argument", "destruction-body"})
        workdir = Path(directory) / "released"
        workdir.mkdir()
        check(gti, "released", {"main.gti": RELEASED_MAIN,
                                "library.gti": RELEASED_LIBRARY}, workdir,
              "main.gti", set(), {"mir-steps", "outside-profile"})
        workdir = Path(directory) / "ended"
        workdir.mkdir()
        check(gti, "ended", {"main.gti": ENDED_MAIN,
                             "library.gti": RELEASED_LIBRARY}, workdir,
              "main.gti", set(), {"mir-steps", "outside-profile"})
    print("macro step trace tests passed")


if __name__ == "__main__":
    main()
