"""Insert an invalid row separator into an otherwise consistent catalog."""

import hashlib
from pathlib import Path

metadata, = Path("build/gti/cache").glob("v*/*/metadata")
original = metadata.read_bytes()
catalog = b"".join(line[5:] for line in original.splitlines(keepends=True)
                   if line.startswith(b"case "))
broken = catalog.replace(b"operation/replace", b"operation/re/place")
assert broken != catalog
metadata.write_bytes(
    original.replace(b"operation/replace", b"operation/re/place")
    .replace(hashlib.sha256(catalog).hexdigest().encode(),
             hashlib.sha256(broken).hexdigest().encode())
)
