"""A construction with no selected constructor stages in both engines and
fails, alike, only where it is reached."""
import os
import re
import subprocess
import sys

row = re.compile(r"^macro-execution engine=\S+ (steps=\d+ failure=\d+ "
                 r"function=\d+ block=\d+ instruction=\d+)$", re.M)


def run(engine, main, steps=None):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    args = [sys.argv[1], main, "--emit-mir", "-o", os.devnull]
    if steps:
        args += ["--constexpr-steps", str(steps)]
    result = subprocess.run(args, capture_output=True, text=True, env=env,
                            timeout=60)
    rows = row.findall(result.stderr)
    assert len(rows) <= 1 and (rows or steps), (engine, main, result.stderr)
    notes = [re.sub(r"^\S*/", "", line) for line in result.stderr.splitlines()
             if ": error[" in line or ": note:" in line]
    return result.returncode, rows, notes


for main, code, failure in [("unreached.gti", 0, "failure=0"),
                            ("reached.gti", 65, "failure=1")]:
    interpreter, native = run("interpreter", main), run("aot", main)
    assert interpreter == native, (main, interpreter, native)
    assert interpreter[0] == code and failure in interpreter[1][0], interpreter
# Every budget up to the refusal stops alike.
steps = int(re.search(r"steps=(\d+)", run("interpreter", "reached.gti")[1][0])[1])
for limit in range(1, steps + 3):
    interpreter = run("interpreter", "reached.gti", limit)
    native = run("aot", "reached.gti", limit)
    assert interpreter == native, (limit, interpreter, native)
