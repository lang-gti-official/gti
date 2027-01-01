# `files.py save` notes every file of the build, `files.py compare` compares.
# native-discovery is left out: two builds without the check differ there.
import hashlib
import json
import sys
from pathlib import Path

found = {
    str(path): hashlib.sha256(path.read_bytes()).hexdigest()
    for path in sorted(Path("build").rglob("*"))
    if path.is_file() and "native-discovery" not in path.parts
}
for kind in ("object-entry-v1", "codegen-unit-v1"):
    assert any(kind in name for name in found), f"no {kind}"
saved = Path("files.json")
if sys.argv[1] == "save":
    saved.write_text(json.dumps(found))
else:
    before = json.loads(saved.read_text())
    different = [
        name for name in before.keys() | found.keys()
        if before.get(name) != found.get(name)
    ]
    assert not different, sorted(different)
