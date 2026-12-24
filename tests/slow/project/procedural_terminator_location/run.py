"""Stops at a block terminator (instruction 0) inside a macro's helpers.

Every budget in a window, and each pinned budget, runs under both engines; they must agree, and a
stop at instruction 0 must name where it stopped in library.gti, never the
macro call in main.gti. Eight budgets pin the exact file:line:col. They were
derived on the RFC line and are the locations main's interpreter reports at
the same budgets; a build without the instruction-0 rule names main.gti:2:33
at every one of them.
"""
import os
import re
import subprocess
import sys

row = re.compile(r"^macro-execution engine=\S+ (steps=\d+ failure=(\d+) "
                 r"function=\d+ block=\d+ instruction=(\d+))$", re.M)
note = re.compile(r"^(\S+?):(\d+):(\d+): note: Evaluation stopped here\.$", re.M)
# By --constexpr-steps limit, covering the terminator's own value or
# statement (20, 28, 33, 91, 97, 100), the block's last located instruction
# (38) and the statement a loop's exit continues to (53).
PINNED = {20: ("library.gti", 16, 14), 28: ("library.gti", 12, 20),
          33: ("library.gti", 12, 25), 38: ("library.gti", 6, 15),
          53: ("library.gti", 8, 10), 91: ("library.gti", 7, 25),
          97: ("library.gti", 7, 36), 100: ("library.gti", 7, 32)}


def run(engine, limit):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o",
                             os.devnull, "--constexpr-steps", str(limit)],
                            capture_output=True, text=True, env=env, timeout=60)
    rows = row.findall(result.stderr)
    if not rows:  # the budget ran out before the macro's own execution
        return result.returncode, None, [], ("", "", "")
    assert len(rows) == 1, (engine, limit, result.stderr)
    notes = [(os.path.basename(path), int(line), int(column))
             for path, line, column in note.findall(result.stderr)]
    return result.returncode, rows[0][0], notes, rows[0]


terminators = 0
pinned = 0
# The window covers the macro's start (limit 19) through several loop
# iterations; the later pins add the inner loop's terminators.
for limit in sorted(set(range(18, 57)) | set(PINNED)):
    interpreter, native = run("interpreter", limit), run("aot", limit)
    assert interpreter[:3] == native[:3], (limit, interpreter, native)
    code, _, notes, (_, failure, instruction) = interpreter
    assert code != 0, (limit, interpreter)
    if failure == "4" and instruction == "0":
        terminators += 1
        assert notes and notes[0][0] == "library.gti", (limit, notes)
    if limit in PINNED:
        assert failure == "4" and instruction == "0", (limit, interpreter)
        assert notes == [PINNED[limit]], (limit, notes)
        pinned += 1
assert terminators >= 12 and pinned == len(PINNED), (terminators, pinned)
