"""Observe the same admitted producer across processes and invocation edits."""
import os
from pathlib import Path
import re
import subprocess
import sys

compiler = sys.argv[1]
library = Path("library.gti")
source = library.read_text()
main = Path("main.gti")
program = main.read_text()


def keys(expected, *flags):
    output = Path("result").resolve()
    output.unlink(missing_ok=True)
    result = subprocess.run(
        [compiler, str(main), "-o", output, *flags],
        env=dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
                 GTI_TRACE_MACRO_LIBRARY_KEYS="1", GTI_MACRO_DISABLE_REPLAY="1"),
        capture_output=True, text=True, timeout=15,
    )
    log = result.stderr
    assert result.returncode == 0, log
    assert subprocess.run([output], timeout=5).returncode == expected, log
    records = re.findall(
        r"^macro-library-key request=(\d+) producer=([0-9a-f]{64}) key=([0-9a-f]{64})$", log, re.M
    )
    requests = re.findall(r"^macro-request request=(\d+) producer=(\w+) name=\S+ engine=aot ", log, re.M)
    entries = re.findall(r"^macro-native request=(\d+) calls=1 ", log, re.M)
    assert len(records) == 3 and len(set(entries)) == 3, log
    assert [(r, p) for r, p, _ in records] == requests, log
    assert [r for r, _, _ in records] == entries, log
    assert "macro-run " not in log and "macro-replay" not in log, log
    return [key for _, _, key in records]


first = keys(23)
assert first[0] == first[1] != first[2], first
main.write_text(program.replace("{7}", "{123}"))
assert keys(139) == first
assert keys(139, "--constexpr-steps", "500000") == first
Path("theme.txt").write_text("alt")
assert keys(10) == first
Path("theme.txt").write_text("old")
assert keys(139) == first
library.write_text(source.replace("return 3;", "return 4;"))
edited = keys(139)
assert edited[0] == edited[1] != first[0] and edited[2] == first[2], edited
