"""Compile one macro with and without each variable, in both orders."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

HOME = Path(pwd.getpwuid(os.geteuid()).pw_dir)
CASES = [{"SDKROOT": "/nonexistent-sdk"}, {"MACOSX_DEPLOYMENT_TARGET": "13.0"},
         {"DEVELOPER_DIR": "/nonexistent-tools", "LD_RUN_PATH": "/nonexistent-run-path"},
         {"GTI_TRACE_MACRO_STEPS": "1", "GTI_TRACE_MACRO_INVENTORY": "1"}]


def run(namespace, state, case):
    env = dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_CACHE_NAMESPACE=namespace, **case)
    env.pop("GTI_MACRO_DISABLE_CACHE", None)
    result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull],
                            capture_output=True, text=True, timeout=60, env=env)
    assert result.returncode == 0, (case, result.stderr[-2000:])
    for kind in ("proof", "library"):
        assert re.findall(rf"^macro-{kind} .*?state=(\w+)", result.stderr, re.M) == [state], \
            (case, kind, result.stderr[-2000:])


images = []
for case in CASES:
    for first, second in ((case, {}), ({}, case)):
        namespace = secrets.token_hex(32)
        try:
            run(namespace, "miss", first)
            # A record is a tag over this namespace followed by the image.
            store = HOME / ".gti-macro-libraries-v1" / namespace
            images.append([(p.name, p.read_bytes()[64:]) for p in store.iterdir()
                           if re.fullmatch("[0-9a-f]{64}", p.name)])
            assert len(images[-1]) == 1 and images[-1] == images[0], case
            run(namespace, "hit", second)
        finally:
            for kind in ("expansions", "producers", "libraries"):
                shutil.rmtree(HOME / f".gti-macro-{kind}-v1" / namespace, ignore_errors=True)
