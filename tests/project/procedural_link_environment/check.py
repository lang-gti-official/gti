"""Link one macro under hostile linker variables and compare the images."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

HOME = Path(pwd.getpwuid(os.geteuid()).pw_dir)
CASES = [{}, {"SDKROOT": "/nonexistent-sdk"}, {"MACOSX_DEPLOYMENT_TARGET": "13.0"},
         {"DEVELOPER_DIR": "/nonexistent-tools"}, {"LD_RUN_PATH": "/nonexistent-run-path"},
         {"ZERO_AR_DATE": "1", "LDEMULATION": "elf_i386"}]
seen = []
for case in CASES:
    namespace = secrets.token_hex(32)
    env = dict(os.environ, GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_CACHE_NAMESPACE=namespace, **case)
    env.pop("GTI_MACRO_DISABLE_CACHE", None)
    store = HOME / ".gti-macro-libraries-v1" / namespace
    try:
        run = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull],
                             capture_output=True, text=True, timeout=60, env=env)
        assert run.returncode == 0, (case, run.stderr[-2000:])
        assert re.search(r"state=miss .* links=1 .* published=1", run.stderr), run.stderr
        # The record is a tag over this namespace followed by the image.
        seen.append([(p.name, p.read_bytes()[64:]) for p in store.iterdir()
                     if re.fullmatch("[0-9a-f]{64}", p.name)])
        assert len(seen[-1]) == 1 and seen[-1] == seen[0], case
    finally:
        for kind in ("expansions", "producers", "libraries"):
            shutil.rmtree(HOME / f".gti-macro-{kind}-v1" / namespace, ignore_errors=True)
