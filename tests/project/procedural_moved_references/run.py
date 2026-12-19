"""A member moved out through a pointer, then reached again through a
borrow or a reference: the evaluator reads a borrowed place, a raw or owned
borrow's pointee and a reference value's referent whole, so a borrow of the
whole object (by name, through its owner, through a vector's element
access, or a raw borrow) fails, and a read through a reference parameter
fails over the moved member but not beside it. A reference bound to the
moved member itself fails, one bound to its object does not, and replacing
the member through that reference restores it. Both macro engines stop
alike, also one budget before the end and at it."""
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
cases = [("borrow_local.gti", 65, 3),
         ("borrow_owned.gti", 65, 3),
         ("borrow_element.gti", 65, 3),
         ("raw_borrow_element.gti", 65, 3),
         ("param_local.gti", 65, 3),
         ("param_element.gti", 65, 3),
         ("param_sibling.gti", 0, 0),
         ("borrow_whole.gti", 65, 3),
         ("bind_moved.gti", 65, 3),
         ("replace_through_reference.gti", 0, 0)]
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
