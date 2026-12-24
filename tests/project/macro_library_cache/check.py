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
import time

namespace = secrets.token_hex(32)
root = Path(pwd.getpwuid(os.geteuid()).pw_dir) / ".gti-macro-libraries-v1" / namespace
proofs = root.parent.parent / ".gti-macro-producers-v1" / namespace
expansions = root.parent.parent / ".gti-macro-expansions-v1" / namespace  # Holds the stores' total.
assert not root.exists() and not proofs.exists()
env = dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
           GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_CACHE_NAMESPACE=namespace)


# Resident libraries are on by default under aot. There a worker that dies
# before its reply is a defect of the resident worker: the request runs once
# more on a fresh one-shot worker (RFC 0020 Phase 5, A-1). The test stops that
# worker the same way, so the outcome is the one-shot outcome, never retried
# again. Validation and GTI_MACRO_RESIDENT=off (macro_library_cache_off) never
# retry.
resident = os.environ.get("GTI_MACRO_RESIDENT", "on")
retried = resident == "on" and not os.environ.get("GTI_COMPILER_VALIDATION")


def run(name, *args, **settings):
    command = args or ("main.gti", "--emit-mir", "-o", name + ".mir")
    result = subprocess.run([sys.argv[1], *command], env=dict(env, **settings),
                            capture_output=True, text=True, timeout=15)
    log = result.stderr
    assert result.returncode == 0, log
    states = re.findall(r"^macro-library request=\d+ key=\w+ state=(\w+) ", log, re.M)
    assert len(states) == 1, log
    # With resident libraries on, a refused record (damaged, truncated,
    # swapped, linked, readable or a symlink) is never loaded: the one load is
    # of the image this process compiled, not the store's (RFC 0020 Phase 5,
    # R5-4). Only a hit loads a stored library.
    summary = re.findall(r"^macro-resident summary compilations=(\d+) links=\d+ loads=(\d+) "
                         r"resident_hits=\d+ store_hits=(\d+) ", log, re.M)
    if resident == "on" and states[0] in ("hit", "miss", "invalid"):
        assert len(summary) == 1, log
        compiled, loads, stored = map(int, summary[0])
        assert (compiled, loads, stored) == ((0, 1, 1) if states[0] == "hit" else (1, 1, 0)), log
    elif resident == "off":
        assert not summary, log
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
    # A later publication removes a day-old leftover, in the store and among
    # link directories, and nothing that may be live or is not its own.
    temporary = Path("temporary").resolve()
    old = time.time() - 2 * 24 * 60 * 60
    for name, age in (("gti-macro-Old111", old), ("gti-macro-New111", None),
                      ("gti-macro-Kept11", old), ("gti-macro-longer-name", old)):
        link = temporary / name
        link.mkdir(parents=True)
        files = [link / "helper.o"] + [link / "mine"] * (name == "gti-macro-Kept11")
        for path in (*files, link):
            path.is_dir() or path.write_bytes(b"x")
            age is None or os.utime(path, (age, age))
    pending = [root / (".pending-" + digit * 32) for digit in "ab"]
    for path in (*pending, root / ".pending-interrupted"):
        path.write_bytes(original[:100])
    for path in (pending[0], root / ".pending-interrupted"):
        os.utime(path, (old, old))
    record.unlink()
    assert run("swept", TMPDIR=str(temporary)) == "miss"
    assert sorted(p.name for p in root.iterdir()) == sorted(
        [".pending-" + "b" * 32, ".pending-interrupted", record.name])
    assert sorted(str(p.relative_to(temporary)) for p in temporary.rglob("*")) == [
        "gti-macro-Kept11", "gti-macro-Kept11/mine",
        "gti-macro-New111", "gti-macro-New111/helper.o",
        "gti-macro-longer-name", "gti-macro-longer-name/helper.o"]
    pending[1].unlink()

    # Only a private file of this user with one name is a record, in a
    # private directory.
    os.chmod(record, 0o644)
    assert run("readable") == "invalid" and run("private") == "hit"
    second = root / ".second-name"
    os.link(record, second)
    assert run("linked") == "invalid" and run("single") == "hit"
    second.unlink()
    os.chmod(root, 0o755)
    assert run("open-directory") == "unavailable"
    os.chmod(root, 0o700)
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
            workers = 0
            for line in proc.stderr:
                log.append(line)
                worker = re.match(r"macro-worker request=\d+ pid=(\d+) parent=(\d+) ", line)
                if worker and int(worker[2]) == proc.pid:
                    workers += 1
                    os.kill(int(worker[1]), number)
                    stopped = True
            assert proc.wait(timeout=10) != 0 and stopped, log
            assert workers == (2 if retried else 1), log
        log = "".join(log)
        # The retry is reported, and its worker is a one-shot worker.
        assert retried == ("macro-resident retry request=" in log), log
        assert not retried or log.count(" resident=1") == 1, log
        return log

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
    shutil.rmtree(expansions, ignore_errors=True)
