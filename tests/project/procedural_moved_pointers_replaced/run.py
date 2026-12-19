"""A member moved out through a pointer into a local's member or a fixed
array's element (completing), a member of a fixed array's element moved by
name and read through a pointer, a member moved through a pointer and then
again by name (both failing), and a vector element's member moved by name
before the whole element is replaced through a pointer (completing). Both
macro engines stop alike, also one budget before the end and at it; and a
member moved through a pointer to a nested member, also inside each
interpreter charge of several steps."""
import os
import re
import subprocess
import sys

row = re.compile(r"^macro-execution engine=\S+ (steps=(\d+) failure=(\d+) "
                 r"function=\d+ block=\d+ instruction=\d+)$", re.M)


def run(engine, main, steps=None):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    args = [sys.argv[1], main, "--emit-mir", "-o", os.devnull]
    if steps:
        args += ["--constexpr-steps", str(steps)]
    result = subprocess.run(args, capture_output=True, text=True, env=env,
                            timeout=60)
    assert result.returncode != 64, (engine, main, steps, result.stderr)
    rows = row.findall(result.stderr)
    assert len(rows) <= 1 and (rows or steps), (engine, main, result.stderr)
    notes = [re.sub(r"^\S*/", "", line) for line in result.stderr.splitlines()
             if ": error[" in line or ": note:" in line]
    return result.returncode, [r[0] for r in rows], notes, rows


total = 1000000


def requested(main):
    env = dict(os.environ, GTI_MACRO_ENGINE="interpreter",
               GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1")
    result = subprocess.run([sys.argv[1], main, "--emit-mir", "-o", os.devnull,
                             "--constexpr-steps", str(total)],
                            capture_output=True, text=True, env=env,
                            timeout=60)
    found = re.findall(r"^macro-request .* steps=(\d+)", result.stderr, re.M)
    assert len(found) == 1, (main, result.stderr)
    return int(found[0])


# (main, exit code, the macro's failure: 0 completes, 3 non-constant
# reference)
cases = [('element_replaced.gti', 0, 0),
         ('heap_twice.gti', 65, 3),
         ('nested_pointer_move.gti', 0, 0)]
for main, code, failure in cases:
    interpreter, native = run("interpreter", main), run("aot", main)
    assert interpreter[:3] == native[:3], (main, interpreter, native)
    assert interpreter[0] == code, (main, interpreter)
    assert int(interpreter[3][0][2]) == failure, (main, interpreter)
    # The total budget includes staging before the macro runs: the request
    # reports the steps left for the macro under a known total.
    steps = int(interpreter[3][0][1])
    staged = total - requested(main)
    for limit in (staged + steps - 1, staged + steps):
        a = run("interpreter", main, limit)
        b = run("aot", main, limit)
        assert a[:3] == b[:3], (main, limit, a, b)


def charges(main):
    # The interpreter's own charges (GTI_TRACE_MACRO_STEPS): the macro
    # evaluation's limit, and each charge's (before, amount, site).
    env = dict(os.environ, GTI_MACRO_ENGINE="interpreter",
               GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1",
               GTI_TRACE_MACRO_STEPS="1")
    result = subprocess.run([sys.argv[1], main, "--emit-mir", "-o", os.devnull,
                             "--constexpr-steps", str(total)],
                            capture_output=True, text=True, env=env,
                            timeout=60)
    steps = re.findall(r"^macro-step eval=(\d+) request=\S+ before=(\d+) "
                       r"amount=(\d+) .* function=(\d+) block=(\d+) "
                       r"instruction=(\d+)$", result.stderr, re.M)
    # The macro's own evaluation: the one whose charges carry its request.
    evals = {step[0] for step in steps}
    assert len(evals) == 1, (main, evals)
    begins = re.findall(r"^macro-step-begin eval=%s .*limit=(\d+)"
                        % evals.pop(), result.stderr, re.M)
    assert len(begins) == 1, (main, result.stderr[-2000:])
    return int(begins[0]), [step[1:] for step in steps]


# One interpreter charge of several steps is paid natively as one debit: a
# budget inside it stops both engines before it, not part way through.
for main in ('nested_pointer_move.gti',):
    limit, steps = charges(main)
    seen = set()
    for before, amount, *site in steps:
        if int(amount) < 2 or (tuple(site), amount) in seen:
            continue
        seen.add((tuple(site), amount))
        budget = total - (limit - (int(before) + 1))
        a = run("interpreter", main, budget)
        b = run("aot", main, budget)
        assert a[:3] == b[:3], (main, budget, site, amount, a, b)
