from hashlib import sha256
from pathlib import Path
import sys

action = sys.argv[1]
if action in ("save", "compare"):
    executable, = Path("build/gti").glob("dev/*/app")
    digest = sha256(executable.read_bytes()).hexdigest()
    saved = Path("warm.sha256")
    if action == "save":
        saved.write_text(digest)
    else:
        assert digest == saved.read_text(), "warm and fresh executables differ"
elif action == "corrupt":
    receipt, = Path("build/gti/cache/runtime-text-v1").iterdir()
    receipt.write_bytes(b"truncated")
else:
    edits = {
        "first": ('"grey", "grey"', '"blue", "grey"'),
        "second": ('"blue", "grey"', '"blue", "blue"'),
        "resize": ('"blue", "blue"', '"amber", "blue"'),
        "repair": ('"amber", "blue"', '"green", "blue"'),
        "generic": ('"anchor"', '"revised label"'),
        "invalid": ("return compare(", "return missing_function("),
    }
    source = Path("main.gti")
    old, new = edits[action]
    text = source.read_text()
    assert text.count(old) == 1
    source.write_text(text.replace(old, new))
