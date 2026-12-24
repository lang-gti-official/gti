# The manifest records the digest of the exact bytes expanded by the macro.
import hashlib
from pathlib import Path

record, = Path("build/gti/cache/macro-inputs-v2").iterdir()
header, entry = record.read_text().splitlines()
assert header == "gti-macro-inputs-v2"
assert entry.startswith('file "' + hashlib.sha256(b"first").hexdigest() + '" ')
