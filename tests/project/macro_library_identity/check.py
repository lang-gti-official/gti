"""Observe the same admitted producer across processes and invocation edits.

GTI_TEST_RESIDENT selects resident libraries off (a fresh worker per request,
the default) or on (the aot default: a key's first request in a process reads
the store or compiles, later requests in that process reuse the resident
image).
"""
import os
import pwd
import secrets
import shutil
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
        env=dict(os.environ, GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
                 GTI_MACRO_RESIDENT=mode, GTI_MACRO_RESIDENT_IDLE="0",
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
    if mode == "off":
        loads = re.findall(
            r"^macro-library request=(\d+) key=(\w+) state=(\w+) compilations=(\d) "
            r"links=(\d) loads=1 executions=1 published=(\d)$", log, re.M
        )
        expected_loads = []
        for request, _, key in records:
            cold = ("miss", "1", "1", "1")
            warm = ("hit", "0", "0", "0")
            expected_loads.append((request, key, *(warm if key in seen else cold)))
            seen.add(key)
        assert loads == expected_loads, log
    else:
        # The same store reads and writes, once per key in this process: a
        # later request for a key reuses the resident image (no load).
        loads = re.findall(
            r"^macro-library request=(\d+) key=(\w+) state=(\w+) compilations=(\d) "
            r"links=(\d) loads=(\d) executions=1 published=(\d) resident_hits=(\d) "
            r"evictions=0 resident_retries=0 worker=\d+ worker_serial=1 generation=\d+ "
            r"waited=0 mode=on resident_key=[0-9a-f]{64}$", log, re.M
        )
        expected_loads, here = [], set()
        for request, _, key in records:
            if key in here:
                expected_loads.append((request, key, "resident", "0", "0", "0", "0", "1"))
            elif key in seen:
                expected_loads.append((request, key, "hit", "0", "0", "1", "0", "0"))
            else:
                expected_loads.append((request, key, "miss", "1", "1", "1", "1", "0"))
            here.add(key)
            seen.add(key)
        assert loads == expected_loads, log
        assert all(int(row[5]) + int(row[7]) == 1 for row in loads), log
    return [key for _, _, key in records]


def scenario():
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


# Resident libraries off here, on in macro_library_identity_resident.
for mode in (os.environ.get("GTI_TEST_RESIDENT", "off"),):
    assert mode in ("off", "on"), mode
    namespace = secrets.token_hex(32)
    root = Path(pwd.getpwuid(os.geteuid()).pw_dir) / ".gti-macro-libraries-v1" / namespace
    proofs = root.parent.parent / ".gti-macro-producers-v1" / namespace
    assert not root.exists() and not proofs.exists()
    seen = set()
    library.write_text(source)
    main.write_text(program)
    Path("theme.txt").unlink(missing_ok=True)
    try:
        scenario()
    finally:
        shutil.rmtree(root, ignore_errors=True)
        shutil.rmtree(proofs, ignore_errors=True)
        shutil.rmtree(root.parent.parent / ".gti-macro-expansions-v1" / namespace, ignore_errors=True)
