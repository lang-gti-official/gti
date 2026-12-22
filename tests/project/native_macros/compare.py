"""Compare independent compiler processes, including the exact MIR or error."""
import os
from pathlib import Path
import re
import subprocess
import sys


# Keep the child deadline in step with the transcript runner's budget.
COMMAND_TIMEOUT = 12 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))


def run(mode, options):
    output = Path(mode + ".mir")
    output.unlink(missing_ok=True)
    env = dict(os.environ, GTI_NATIVE_MACROS=mode, GTI_NATIVE_MACRO_TRACE="1",
               GTI_TRACE_MACRO_UNITS="1")
    result = subprocess.run(
        [sys.argv[1], "main.gti", "--emit-mir", "-o", output, "--progress=never", *options],
        capture_output=True, text=True, env=env, timeout=COMMAND_TIMEOUT,
    )
    traces = []
    diagnostic = []
    engines = []
    for line in result.stderr.splitlines():
        # The unit trace names the engine that ran each request: jit for the
        # in-process native engine.
        if line.startswith("macro-execution "):
            engines.append(re.match(r"macro-execution engine=(\w+) ", line)[1])
        elif line.startswith("macro-"):
            continue
        elif line.startswith(("native macro:", "interpreted macro:")):
            engine = "native" if mode == "force" else "interpreted"
            assert line.startswith(engine + " macro:"), line
            row = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
            assert (row["entries"] > 0) == (mode == "force"), line
            traces.append(row)
        else:
            diagnostic.append(line)
    assert traces, result.stderr
    assert engines == ["jit" if mode == "force" else "interpreter"] * len(traces), result.stderr
    return (result.returncode, "\n".join(diagnostic),
            output.read_bytes() if output.exists() else None,
            [row["steps"] for row in traces]), traces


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
    expected, _ = run("interpret", options)
    actual, rows = run("force", options)
    assert actual == expected, (invocation, expected[:2], actual[:2])
    status, diagnostic, mir, steps = actual
    if error:
        assert status == 65 and error in diagnostic and mir is None, actual[:2]
    else:
        assert status == 0 and mir and len(steps) == 2
        assert all(r["entries"] >= 2 and r["arithmetic"] >= 5 for r in rows), rows
