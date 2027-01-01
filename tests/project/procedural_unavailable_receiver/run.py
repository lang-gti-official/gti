"""A call to a method that is not constexpr, with a mutable receiver: the
closure stages, an unreached call costs nothing, a reached one fails with
the callee's name, and std::string::swap runs. Both engines alike."""
import os
import re
import subprocess
import sys

row = re.compile(r"^macro-execution engine=\S+ (steps=\d+ failure=\d+ "
                 r"function=\d+ block=\d+ instruction=\d+)$", re.M)


def run(engine, main):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    result = subprocess.run([sys.argv[1], main, "--emit-mir", "-o",
                             os.devnull], capture_output=True, text=True,
                            env=env, timeout=60)
    rows = row.findall(result.stderr)
    assert len(rows) == 1, (engine, main, result.stderr)
    notes = [re.sub(r"^\S*/", "", line) for line in result.stderr.splitlines()
             if ": error[" in line or ": note:" in line]
    return result.returncode, rows[0], notes


for main, code, failure, message in [
        ("unreached.gti", 0, "failure=0", None),
        ("reached.gti", 65, "failure=13", "'Inner::bump' is not constexpr."),
        ("swap.gti", 0, "failure=0", None)]:
    interpreter, native = run("interpreter", main), run("aot", main)
    assert interpreter == native, (main, interpreter, native)
    assert interpreter[0] == code and failure in interpreter[1], interpreter
    if message:
        assert any(message in note for note in interpreter[2]), interpreter
