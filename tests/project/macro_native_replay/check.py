"""Compare cold, replayed, changed and bypassed native requests by identity."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

namespace = secrets.token_hex(32)
home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
roots = [home / f".gti-macro-{kind}-v1" / namespace
         for kind in ("expansions", "producers", "libraries")]
assert all(not root.exists() for root in roots)
env = dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
           GTI_MACRO_CACHE_NAMESPACE=namespace)
env.pop("GTI_MACRO_DISABLE_REPLAY", None)
source = Path("main.gti")
original = source.read_text()


def run(expected, replay, *args, **settings):
    output = Path("result").resolve()
    output.unlink(missing_ok=True)
    result = subprocess.run([sys.argv[1], "main.gti", "-o", output, *args],
                            capture_output=True, text=True, timeout=20,
                            env=dict(env, **settings))
    log = result.stderr
    if isinstance(expected, int):
        assert result.returncode == 0, log
        assert subprocess.run([output], timeout=5).returncode == expected, log
    else:
        assert result.returncode == 65 and expected in log, log
    calls = re.findall(r"^macro-request request=(\d+) producer=\w+ name=(\w+) engine=aot ", log, re.M)
    hits = re.findall(r"^macro-replay request=(\d+) engine=aot steps=\d+ observations=\d+ "
                      r"compilations=0 links=0 loads=0 executions=0$", log, re.M)
    workers = re.findall(r"^macro-worker request=(\d+) ", log, re.M)
    assert calls and sorted(hits + workers) == sorted(i for i, _ in calls), log
    if replay == "all":
        assert hits == [i for i, _ in calls], log
    else:
        assert [name for i, name in calls if i in hits] == replay, log
    assert len(workers) == log.count("macro-native ") == log.count("macro-library "), log
    assert "macro-run " not in log, log
    return (re.findall(r"^macro-execution engine=aot (.*)$", log, re.M),
            [line for line in log.splitlines() if ": error[" in line or ": note:" in line])


try:
    outer = ["identity", "identity"]
    all_calls = ["identity", "theme", "identity"]
    run(5, [], GTI_MACRO_DISABLE_CACHE="1")
    assert not any(root.exists() for root in roots)
    cold = run(5, [])
    assert run(5, all_calls) == cold
    assert run(5, [], GTI_MACRO_DISABLE_REPLAY="1") == cold
    selection = Path("selection.txt")
    selection.write_text("a.txt")
    failure = run("missing theme", outer)
    assert run("missing theme", all_calls) == failure
    Path("a.txt").write_text("red")
    run(6, outer)
    Path("a.txt").write_text("tan")
    run(7, outer)
    Path("b.txt").write_text("red")
    selection.write_text("b.txt")
    run(6, outer)
    Path("a.txt").unlink()
    run(6, all_calls)
    # The caller is always checked, even after moving a valid invocation.
    source.write_text("\n\n" + original.replace("int local", "int other"))
    moved = run("Undefined name 'local'", "all")
    assert moved == run("Undefined name 'local'", [], GTI_MACRO_DISABLE_REPLAY="1")
    source.write_text(original)
    # The outer capture and expansion and the inner capture debit 130 steps.
    # The inner native call takes 377 more. Recheck the exact boundary.
    for limit, expected in (("506", "execution-step limit"), ("507", 6), ("508", 6)):
        args = ("--constexpr-steps", limit)
        baseline = run(expected, [], *args, GTI_MACRO_DISABLE_REPLAY="1")
        assert run(expected, [], *args) == baseline
        assert run(expected, "all", *args) == baseline
    for record in roots[0].iterdir():
        record.write_bytes(record.read_bytes()[:80])
    run(6, [])
    run(6, all_calls)
finally:
    for root in roots:
        shutil.rmtree(root, ignore_errors=True)
