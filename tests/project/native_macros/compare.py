"""Compare independent compiler processes, including the exact MIR or error."""
import os
from pathlib import Path
import re
import subprocess
import sys


# Keep the child deadline in step with the transcript runner's budget.
COMMAND_TIMEOUT = 12 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))


def run(engine, options):
    output = Path(engine + ".mir")
    output.unlink(missing_ok=True)
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    result = subprocess.run(
        [sys.argv[1], "main.gti", "--emit-mir", "-o", output, "--progress=never", *options],
        capture_output=True, text=True, env=env, timeout=COMMAND_TIMEOUT,
    )
    traces = []
    diagnostic = []
    for line in result.stderr.splitlines():
        # The unit trace names the engine that ran each request.
        if line.startswith("macro-execution "):
            assert line.startswith(f"macro-execution engine={engine} "), line
            traces.append({k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)})
        elif not line.startswith("macro-"):
            diagnostic.append(line)
    assert traces, result.stderr
    assert ("macro-worker " in result.stderr) == (engine == "aot"), result.stderr
    return (result.returncode, "\n".join(diagnostic),
            output.read_bytes() if output.exists() else None,
            traces)


for invocation, error, options in [
    ("choose!({local}) + choose!({7})", "", []),
    ("choose!({missing})", "GTI-S2001", []),
    ("choose!({local other})", "expected one token", []),
    ("overflow!({0})", "Integer overflow", []),
    ("choose!({local})", "execution-step limit exceeded", ["--constexpr-steps", "64"]),
]:
    Path("main.gti").write_text(
        'import "library.gti";\nint main() { int local = 13; return ' + invocation + '; }\n'
    )
    expected = run("interpreter", options)
    actual = run("aot", options)
    assert actual == expected, (invocation, expected[:2], actual[:2])
    status, diagnostic, mir, traces = actual
    if error:
        assert status == 65 and error in diagnostic and mir is None, actual[:2]
    else:
        assert status == 0 and mir and len(traces) == 2
