"""Per-load image directories of resident workers (RFC 0020 Phase 5, A-5)."""
import os
import pwd
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import sys
import threading
import time

compiler = sys.argv[1]
home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
namespace = secrets.token_hex(32)
stores = [home / f".gti-macro-{kind}-v1" / namespace for kind in ("producers", "libraries", "expansions")]
temporary = Path("tmp").resolve()


def compile(**settings):
    shutil.rmtree(temporary, ignore_errors=True)
    temporary.mkdir()
    output = Path("result").resolve()
    output.unlink(missing_ok=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("GTI_MACRO", "GTI_TEST_"))}
    env.update(GTI_MACRO_ENGINE="aot", GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_RESIDENT_IDLE="0", TMPDIR=str(temporary), **settings)
    # Watch the temporary directory while the compiler runs: a resident load
    # is a file in a private directory of its own there.
    seen = set()
    with subprocess.Popen([compiler, "main.gti", "-o", str(output)], env=env,
                          stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True) as process:
        def watch():
            while process.poll() is None:
                for path in temporary.glob("gti-macro-*/helper.*"):
                    seen.add(path.relative_to(temporary))
                time.sleep(0.002)

        watcher = threading.Thread(target=watch)
        watcher.start()
        try:
            log = process.communicate(timeout=60)[1]
        finally:
            if process.poll() is None:
                process.kill()
            watcher.join()
    result = process
    loads = log.count("macro-resident worker ") and len(re.findall(r" loads=1 ", log))
    assert loads and seen, (seen, log)
    assert all(re.fullmatch(r"gti-macro-\w{6}", path.parts[0]) and len(path.parts) == 2 and
               path.name in ("helper.o", "helper.dylib", "helper.so") for path in seen), seen
    # Link directories also hold the object; a load directory only the image.
    linked = {path.parts[0] for path in seen if path.name == "helper.o"}
    assert any(path.parts[0] not in linked for path in seen), seen
    assert result.returncode == 0, log
    assert subprocess.run([str(output)], timeout=5).returncode == 0, log
    # Nothing is left in the temporary directory: no image, no directory.
    assert not any(temporary.iterdir()), (list(temporary.rglob("*")), log)
    # The stores hold only their records: no image file of a load.
    for store in stores:
        for path in store.rglob("*") if store.exists() else ():
            assert path.is_file() and re.fullmatch(r"[0-9a-f]{64}|project-.*|\.usage-v1", path.name), path
    return log


try:
    # Cold: one compilation, the other two requests resident.
    log = compile()
    rows = re.findall(r"^macro-library .* state=(\w+) .* loads=(\d) .* resident_hits=(\d) .* mode=on resident_key=[0-9a-f]{64}$", log, re.M)
    assert [r[0] for r in rows] == ["miss", "resident", "resident"], log
    assert sum(int(r[1]) + int(r[2]) for r in rows) == 3, log
    # Warm: read from the store, then resident.
    log = compile()
    rows = re.findall(r"^macro-library .* state=(\w+) ", log, re.M)
    assert rows == ["hit", "resident", "resident"], log
    # A worker killed between requests and one killed with a request in
    # flight: their files go with them.
    if os.environ.get("GTI_COMPILER_VALIDATION"):
        for point in ("between", "reply"):
            log = compile(GTI_TEST_PROCEDURAL_RESIDENT_KILL="1:" + point)
            assert "reason=death" in log, log
finally:
    shutil.rmtree(temporary, ignore_errors=True)
    for store in stores:
        shutil.rmtree(store, ignore_errors=True)
