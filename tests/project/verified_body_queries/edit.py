from hashlib import sha256
from pathlib import Path
import sys

step = sys.argv[1]
if step in ("save", "compare"):
    executable, = Path("build/gti").glob("dev/*/app")
    digest = sha256(executable.read_bytes()).hexdigest()
    saved = Path("warm.sha256")
    if step == "save":
        saved.write_text(digest)
    else:
        assert saved.read_text() == digest, "incremental and fresh executables differ"
elif step == "tamper":
    record, = Path("build/gti/cache/runtime-text-v1").iterdir()
    data = record.read_bytes()
    payload = data[128:].replace(b"flags | 8", b"flags | 7")
    assert payload != data[128:]
    record.write_bytes(data[:64] + sha256(payload).hexdigest().encode() + payload)
else:
    filename, old, new = {
        "logic": ("helper.gti", "flags ^ 3", "flags | 8"),
        "literal": ("main.gti", "1 : 9", "1 : 15"),
        "another": ("main.gti", "1 : 15", "1 : 16"),
        "borrow": ("helper.gti", "return flags | 8;", "state = 3; return flags | 8;"),
    }[step]
    path = Path(filename)
    source = path.read_text()
    assert source.count(old) == 1
    path.write_text(source.replace(old, new))
