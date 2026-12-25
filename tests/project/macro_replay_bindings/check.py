"""Move the calls, change their order and edit only the raw input."""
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


def run(expected, replay):
    output = Path("result").resolve()
    result = subprocess.run([sys.argv[1], "main.gti", "-o", output],
                            capture_output=True, text=True, timeout=20, env=env)
    log = result.stderr
    assert result.returncode == 0, log
    assert subprocess.run([output], timeout=5).returncode == expected, log
    calls = re.findall(r"^macro-request request=(\d+) producer=\w+ name=(\w+) engine=aot ", log, re.M)
    hits = re.findall(r"^macro-replay request=(\d+) engine=aot steps=\d+ observations=\d+ "
                      r"compilations=0 links=0 loads=0 executions=0$", log, re.M)
    workers = re.findall(r"^macro-worker request=(\d+) ", log, re.M)
    assert calls and sorted(hits + workers) == sorted(i for i, _ in calls), log
    assert [name for i, name in calls if i in hits] == replay, log
    assert len(calls) == 2 and len(workers) == log.count("macro-native "), log


try:
    source.write_text('import "library.gti"; int main(){ int saved = 7; return twice_once!({saved}) + raw! { saved }; }')
    run(21, [])
    source.write_text('import "library.gti"; int main(){ int saved = 11; int other = 1; return raw! { saved } + twice_once!({saved}); }')
    run(33, ["raw", "twice_once"])
    source.write_text(source.read_text().replace("{ saved }", "{ other }"))
    run(23, ["twice_once"])
finally:
    for root in roots:
        shutil.rmtree(root, ignore_errors=True)
