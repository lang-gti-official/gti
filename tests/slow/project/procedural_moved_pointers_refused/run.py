"""A member moved out through a pointer where constant execution refuses the
row (a type it cannot hold, also on a branch that never runs) fails at the
refusal and retires nothing; a nested member moved through a pointer before
an array the evaluator refuses is retired first. Both macro engines stop
alike at every budget."""
import os
import re
import subprocess
import sys

row = re.compile(r"^macro-execution engine=\S+ (steps=(\d+) failure=(\d+) "
                 r"function=\d+ block=\d+ instruction=\d+)$", re.M)
total = 1000000


def run(engine, main, steps=total):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    result = subprocess.run([sys.argv[1], main, "--emit-mir", "-o", os.devnull,
                             "--constexpr-steps", str(steps)],
                            capture_output=True, text=True, env=env,
                            timeout=60)
    assert result.returncode != 64, (engine, main, steps, result.stderr)
    rows = row.findall(result.stderr)
    assert len(rows) == 1, (engine, main, steps, result.stderr)
    notes = [re.sub(r"^\S*/", "", line) for line in result.stderr.splitlines()
             if ": error[" in line or ": note:" in line]
    requested = re.findall(r"^macro-request .* steps=(\d+)", result.stderr,
                           re.M)
    return result.returncode, rows[0][0], notes, rows[0], requested


# (main, the macro's failure: 2 unsupported type)
for main, failure in (('null_move.gti', 2), ('null_move_never.gti', 2),
                      ('aggregate_move.gti', 2)):
    if sys.argv[2:] and main not in sys.argv[2:]:
        continue
    interpreter, native = run("interpreter", main), run("aot", main)
    assert interpreter[:3] == native[:3], (main, interpreter, native)
    assert interpreter[0] == 65 and int(interpreter[3][2]) == failure, \
        (main, interpreter)
    # Every budget up to the end: the total includes staging before the
    # macro runs, which the request reports under a known total.
    staged = total - int(interpreter[4][0])
    for steps in range(int(interpreter[3][1]) + 1):
        a = run("interpreter", main, staged + steps)
        b = run("aot", main, staged + steps)
        assert a[:3] == b[:3], (main, steps, a, b)
