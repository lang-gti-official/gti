"""A reference to an element below a pointer reads the element before it
forms the reference; an index past its fixed array fails after that read's
charge. Through a reference (a local or a parameter) the borrow is formed
without a range check and the next read through it fails. Both macro
engines stop alike at every budget, through a pointer to a local, a member
below it, a pointer index into an array of records and a reference, mutable
and read-only; elements inside the array and an argument passed by reference
are controls. A reborrow of a reborrow past the end fails at its first
read, at every budget; inside the array it completes, and the address of a
reference below a pointer into the middle of an object is that element."""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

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


# (main, exit status, the macro's failure: 5 invalid operands, every budget)
cases = (('ref_past.gti', 65, 5, True), ('ref_past_read.gti', 65, 5, True),
         ('member_past.gti', 65, 5, True), ('index_past.gti', 65, 5, True),
         ('ref_local_past.gti', 65, 5, True), ('param_past.gti', 65, 5, True),
         ('call_past.gti', 65, 5, True), ('index_last.gti', 0, 0, False),
         ('ref_uses_past.gti', 65, 5, True), ('ref_local_last.gti', 0, 0, False),
         ('ref_uses_last.gti', 0, 0, False),
         ('ref_last.gti', 0, 0, False), ('member_last.gti', 0, 0, False),
         ('reborrow_past.gti', 65, 5, True),
         ('reborrow_last.gti', 0, 0, False), ('middle_last.gti', 0, 0, False))
with ThreadPoolExecutor(2) as pool:
    for main, status, failure, sweep in cases:
        interpreter, native = run("interpreter", main), run("aot", main)
        assert interpreter[:3] == native[:3], (main, interpreter, native)
        assert interpreter[0] == status and \
            int(interpreter[3][2]) == failure, (main, interpreter)
        if not sweep:
            continue
        # Every budget up to the end: the total includes staging before the
        # macro runs, which the request reports under a known total.
        staged = total - int(interpreter[4][0])

        def both(steps):
            a = run("interpreter", main, staged + steps)
            b = run("aot", main, staged + steps)
            assert a[:3] == b[:3], (main, steps, a, b)
        list(pool.map(both, range(int(interpreter[3][1]) + 1)))
