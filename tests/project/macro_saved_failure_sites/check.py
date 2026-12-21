"""Compare fresh, loaded and replayed stops at block terminators."""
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
common = dict(os.environ, GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_CACHE_NAMESPACE=namespace)
for name in ("GTI_MACRO_DISABLE_REPLAY", "GTI_MACRO_DISABLE_CACHE"):
    common.pop(name, None)
# The interpreter's locations, as procedural_terminator_location pins them:
# the terminator's own value or statement, the block's last located
# instruction (38) and the statement a jump continues to (53).
PINNED = {20: (16, 14), 28: (12, 20), 33: (12, 25), 38: (6, 15),
          53: (8, 10), 91: (7, 25), 97: (7, 36), 100: (7, 32)}


def run(limit, proof, reuse, **settings):
    result = subprocess.run([sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull,
                             "--constexpr-steps", str(limit)], capture_output=True,
                            text=True, timeout=60, env=dict(common, **settings))
    log = result.stderr
    assert result.returncode == 65, log
    assert re.findall(r"^macro-proof request=\d+ state=(\w+) ", log, re.M) == proof, log
    library = re.findall(r"^macro-library request=\d+ key=\w+ state=(\w+) ", log, re.M)
    replayed = re.findall(r"^macro-(replay) request=\d+ engine=aot ", log, re.M)
    assert library + replayed == reuse, (reuse, log)
    row, = re.findall(r"^macro-execution engine=\w+ (.*)$", log, re.M)
    assert " failure=4 " in row and row.endswith(" instruction=0"), log
    return row, [line for line in log.splitlines()
                 if re.match(r"\S+:\d+:\d+: (error|note|warning|hint)", line)]


try:
    for limit, (line, column) in PINNED.items():
        expected = run(limit, [], [], GTI_MACRO_ENGINE="interpreter")
        assert f"library.gti:{line}:{column}: note: Evaluation stopped here." in "\n".join(expected[1])
        # The library does not depend on the limit: only the first is new.
        image = "miss" if limit == next(iter(PINNED)) else "hit"
        aot = dict(GTI_MACRO_ENGINE="aot")
        loaded = dict(aot, GTI_MACRO_DISABLE_REPLAY="1")
        for proof, reuse, settings in (("miss", image, loaded), ("hit", "hit", loaded),
                                       ("hit", "hit", aot), ("hit", "replay", aot)):
            actual = run(limit, [proof], [reuse], **settings)
            assert actual == expected, (limit, proof, reuse, expected, actual)
finally:
    for root in roots:
        shutil.rmtree(root, ignore_errors=True)
