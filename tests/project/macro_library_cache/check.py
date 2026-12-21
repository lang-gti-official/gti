"""Run independent clients against only this test's private namespace."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import signal
import subprocess
import sys

namespace = secrets.token_hex(32)
root = Path(pwd.getpwuid(os.geteuid()).pw_dir) / ".gti-macro-libraries-v1" / namespace
proofs = root.parent.parent / ".gti-macro-producers-v1" / namespace
assert not root.exists() and not proofs.exists()
env = dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
           GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_CACHE_NAMESPACE=namespace)


def run(name, *args, **settings):
    command = args or ("main.gti", "--emit-mir", "-o", name + ".mir")
    result = subprocess.run([sys.argv[1], *command], env=dict(env, **settings),
                            capture_output=True, text=True, timeout=15)
    log = result.stderr
    assert result.returncode == 0, log
    states = re.findall(r"^macro-library request=\d+ key=\w+ state=(\w+) ", log, re.M)
    assert len(states) == 1, log
    return states[0]


try:
    assert run("off", "build", "--no-cache") == "disabled"
    assert not root.exists() and not proofs.exists()
    with ThreadPoolExecutor(2) as pool:
        states = list(pool.map(run, ("one", "two")))
    assert "miss" in states and set(states) <= {"miss", "hit"}, states
    assert run("fresh") == "hit"
    record, = root.iterdir()
    original = record.read_bytes()
    # An abandoned publication cannot supersede the committed generation.
    (root / ".pending-interrupted").write_bytes(original[:100])
    assert run("interrupted") == "hit"
    before = record.stat().st_mtime_ns
    assert run("disabled", GTI_MACRO_DISABLE_CACHE="1") == "disabled"
    assert record.stat().st_mtime_ns == before
    assert run("badspace", GTI_MACRO_CACHE_NAMESPACE="../bad") == "unavailable"

    for damaged in (original[:45], original[:-1] + bytes([original[-1] ^ 1])):
        record.write_bytes(damaged)
        assert run("damaged") == "invalid"
        assert run("recovered") == "hit"

    sentinel = Path("sentinel").resolve()
    sentinel.write_bytes(original)
    record.unlink()
    record.symlink_to(sentinel)
    assert run("symlink") == "invalid"
    assert not record.is_symlink() and sentinel.read_bytes() == original

    macro = Path("macro.gti")
    macro.write_text(macro.read_text().replace("selected", "other"))
    assert run("changed") == "miss"
    other, = (p for p in root.iterdir() if p != record and not p.name.startswith("."))
    other.write_bytes(original)
    assert run("wrong-key") == "invalid"
    assert run("correct-key") == "hit"

    # Kill only the worker spawned by this compiler for the longer input.
    # The host lost the request: nothing is retried, nothing is published and
    # the authenticated library stays saved, because its image did not fail.
    main = Path("main.gti")
    source = main.read_text()
    main.write_text(source.replace("{local}", "{local + 1}"))
    command = [sys.argv[1], "main.gti", "--emit-mir", "-o", "abort.mir",
               "--constexpr-steps", "4000000000"]

    def stop(number):
        with subprocess.Popen(command, env=env, stderr=subprocess.PIPE, text=True) as proc:
            log = []
            stopped = False
            for line in proc.stderr:
                log.append(line)
                worker = re.match(r"macro-worker request=\d+ pid=(\d+) parent=(\d+) ", line)
                if worker and int(worker[2]) == proc.pid:
                    assert not stopped
                    os.kill(int(worker[1]), number)
                    stopped = True
            assert proc.wait(timeout=10) != 0 and stopped, log
        return "".join(log)

    log = stop(signal.SIGKILL)
    assert "macro-host-unavailable engine=aot reason=procedural worker killed by "\
        "signal 9 (SIGKILL)" in log, log
    saved = other.read_bytes()
    assert record.exists() and not list(root.glob(".pending-[0-9a-f]*")), list(root.iterdir())
    main.write_text(source)
    assert run("retry") == "hit"
    assert other.read_bytes() == saved

    # A fault looks the same whoever raised it. It may be the image's own, so
    # the image goes and the next compile makes another.
    main.write_text(source.replace("{local}", "{local + 1}"))
    log = stop(signal.SIGSEGV)
    assert "terminated by signal 11 (SIGSEGV)" in log and "host-unavailable" not in log, log
    assert record.exists() and not other.exists(), list(root.iterdir())
    main.write_text(source)
    assert run("rebuilt") == "miss"
    assert run("reused") == "hit"
finally:
    shutil.rmtree(root, ignore_errors=True)
    shutil.rmtree(proofs, ignore_errors=True)
