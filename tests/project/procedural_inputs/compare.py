"""Verify the package query boundary through independent compiler processes."""

import os
from pathlib import Path
import re
import subprocess
import sys

for engine in ("interpreter", "aot"):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    output = Path("program-" + engine).resolve()
    run = subprocess.run([sys.argv[1], "main.gti", "-o", output], env=env,
                         capture_output=True, text=True, timeout=30)
    log = run.stderr
    assert run.returncode == 0, log
    assert subprocess.run([output], timeout=5).returncode == 42
    assert f"macro-execution engine={engine} steps=40 failure=0" in log, log
    assert "macro-replay" not in log, log
    if engine == "aot":
        ids = re.findall(r"^macro-input request=(\d+) queries=2 observations=0 ", log, re.M)
        assert len(ids) == 1 and f"macro-native request={ids[0]} calls=1 " in log, log
        assert "macro-run " not in log, log
    else:
        assert "macro-run " in log and "macro-input " not in log, log


# A live receiver is checked before the depth test and the method body.
# Its name is available on the issued handle without additional round trips.
library = Path("library.gti")
library.write_text(library.read_text().replace(
    "auto d =", "auto n = p.name(); auto d =").replace(
    "    return std::syntax::parse",
    '    if (n != d.name()) return std::syntax::fail('
    'std::syntax::location(input, 0u64, 1u64), "wrong");\n'
    '    return std::syntax::parse'))
for engine in ("interpreter", "aot"):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    for limit in (29, 52, 100):
        run = subprocess.run([sys.argv[1], "main.gti", "--emit-mir",
                              "--constexpr-steps", str(limit)], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        if limit == 100:
            assert run.returncode == 0, log
            assert f"macro-execution engine={engine} steps=75 failure=0" in log, log
            if engine == "aot":
                assert "queries=2 observations=0" in log, log
        else:
            assert run.returncode == 65, log
            assert "The constant receiver does not retain an exact live value." in log, log
            assert f"steps={limit - 20} failure=4 function=3 block=0 instruction=0" in log, log


# Refusing the bulk append of the second field preserves the remaining
# step. One more step completes the write and reaches the next dispatch.
for engine in ("interpreter", "aot"):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    for limit, steps, site in ((108, 69, 5), (109, 72, 6), (250, 139, None)):
        output = Path(f"records-{limit}-{engine}").resolve()
        run = subprocess.run([sys.argv[1], "nested.gti", "--constexpr-steps", str(limit),
                              "-o", output], env=env, capture_output=True, text=True,
                             timeout=30)
        log = run.stderr
        assert f"macro-execution engine={engine} steps={steps} " in log, log
        if engine == "aot":
            assert "macro-native " in log and "macro-run " not in log, log
        if site is None:
            assert run.returncode == 0, log
            assert subprocess.run([output], timeout=5).returncode == 42
        else:
            assert run.returncode == 65 and not output.exists(), log
            assert f"failure=4 function=0 block=1 instruction={site}" in log, log
            if limit == 108:
                assert "records.gti:13:64: note: Evaluation stopped here." in log, log
