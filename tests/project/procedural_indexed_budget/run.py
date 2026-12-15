"""Compare logical budget boundaries for indexed lifetime operations."""
import os
from pathlib import Path
import re
import subprocess
import sys

template = Path("library.gti").read_text()
marker = "constexpr int helper() {\n  return 42;\n}"
assert template.count(marker) == 1
bodies = {
    "take": "mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); return a[1];}",
    "destroy": "mut int[2] a={1,42}; unsafe {std::destroy_at(&a[1]); return 42;}",
    "sibling": "mut int[2] a={1,42}; unsafe {std::destroy_at(&a[1]); return a[0]+41;}",
}
# Each row is (limit, interpreter trace, forced-native trace). Indexed take
# is a known unsupported operation. The other two shapes must match exactly.
cases = {
    "take": [
        (38, (19, 4, 3, 1, 2), (19, 4, 3, 1, 2)),
        (39, (20, 4, 3, 1, 3), (19, 2, 3, 1, 2)),
        (40, (21, 4, 3, 1, 0), (19, 2, 3, 1, 2)),
        (41, (21, 2, 3, 1, 0), (19, 2, 3, 1, 2)),
        (42, (21, 2, 3, 1, 0), (19, 2, 3, 1, 2)),
    ],
    "destroy": [
        (73, (54, 4, 1, 4, 12), (54, 4, 1, 4, 12)),
        (74, (55, 4, 1, 4, 0), (55, 4, 1, 4, 0)),
        (75, (55, 0, 0, 0, 0), (55, 0, 0, 0, 0)),
        (76, (55, 0, 0, 0, 0), (55, 0, 0, 0, 0)),
    ],
    "sibling": [
        (44, (24, 4, 2, 2, 12), (24, 4, 2, 2, 12)),
        (45, (25, 3, 2, 2, 12), (25, 3, 2, 2, 12)),
        (46, (25, 3, 2, 2, 12), (25, 3, 2, 2, 12)),
    ],
}
for name, rows in cases.items():
    Path("library.gti").write_text(template.replace(
        marker, "constexpr int helper() {\n  " + bodies[name] + "\n}"))
    for limit, interpreter, native in rows:
        diagnostics = {}
        for engine, expected in (("interpreter", interpreter), ("aot", native)):
            env = dict(os.environ, GTI_MACRO_ENGINE=engine,
                       GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1")
            run = subprocess.run([sys.argv[1], "main.gti", "--emit-mir",
                                  "--constexpr-steps", str(limit)],
                                 env=env, capture_output=True, text=True, timeout=20)
            log = run.stderr
            trace = re.findall(
                r"macro-execution engine=" + engine +
                r" steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)",
                log)
            assert len(trace) == 1 and tuple(map(int, trace[0])) == expected, (name, limit, engine, log)
            request = re.findall(r"macro-request request=(\d+) producer=([0-9a-f]+)", log)
            outcome = re.findall(r"macro-outcome request=(\d+) producer=([0-9a-f]+) steps=(\d+) failure=(\d+) sealed=(\d+)", log)
            assert len(request) == len(outcome) == 1, (name, limit, engine, log)
            assert request[0] == outcome[0][:2], (name, limit, engine, log)
            assert outcome[0][2:] == (str(expected[0]), str(expected[1]),
                                      str(int(expected[1] == 0))), (name, limit, engine, log)
            assert run.returncode == (65 if expected[1] else 0), (name, limit, engine, log)
            assert "macro-replay " not in log and "macro-orc " not in log, (name, limit, engine, log)
            if engine == "aot":
                assert len(re.findall(r"macro-native request=" + request[0][0], log)) == 1, (name, limit, log)
                assert "entry=gti_macro_syntax_v12_" + request[0][1] in log, (name, limit, log)
                assert "macro-run " not in log, (name, limit, log)
            else:
                assert "macro-native " not in log, (name, limit, log)
            diagnostics[engine] = [row for row in log.splitlines()
                                   if ": error[" in row or ": note:" in row]
        if name != "take":
            assert diagnostics["interpreter"] == diagnostics["aot"], (name, limit, diagnostics)
