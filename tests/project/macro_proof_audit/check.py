"""Alternate the raw-pointer audit in one namespace; reports match uncached.

A build that enforces the lifetime check saves no proof and reports the same."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

HOME = Path(pwd.getpwuid(os.geteuid()).pw_dir)


def run(namespace, mode, **settings):
    env = dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_CACHE_NAMESPACE=namespace, **settings)
    result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull,
                             "--raw-pointer-audit=" + mode], env=env, text=True,
                            capture_output=True, timeout=30)
    report = [line for line in result.stderr.splitlines()
              if re.search(r":\d+:\d+: (error|warning|note)", line)]
    return re.findall(r"^macro-proof .*? state=(\w+)", result.stderr, re.M), \
        (result.returncode, report)


for check, order in ((check, order) for check in ("0", "1")
                     for order in (("off", "warn"), ("warn", "off"))):
    os.environ["GTI_NATIVE_BORROW_CHECK"] = check
    namespace = secrets.token_hex(32)
    try:
        for mode in order:
            _, report = run(namespace, mode)
            states, again = run(namespace, mode)
            assert set(states) == {"hit" if check == "0" else "bypass"}, (check, order, mode, states)
            _, uncached = run(namespace, mode, GTI_MACRO_DISABLE_CACHE="1")
            assert report == again == uncached, (order, mode, report, again, uncached)
            assert report[0] == 0 and bool(report[1]) == (mode != "off"), report
    finally:
        for kind in ("expansions", "producers", "libraries"):
            shutil.rmtree(HOME / f".gti-macro-{kind}-v1" / namespace, ignore_errors=True)
