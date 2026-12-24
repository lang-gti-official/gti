"""Corrupt the object records of a program with an unresolved library."""
from pathlib import Path
import hashlib
import subprocess
import sys

folder = Path('build/gti/cache/compile-object-v2')
if sys.platform == 'darwin':
    # Apple's linker names the stub, so the whole program is cached instead.
    assert not folder.exists()
    sys.exit()


def rebuilds():
    run = subprocess.run(sys.argv[1:], capture_output=True, text=True)
    assert run.returncode == 10, run.stderr
    assert 'gti: cache bypassed' in run.stderr
    assert 'ignored corrupt compiled GTI object' in run.stderr
    assert 'reused compiled GTI object' not in run.stderr


records = list(folder.iterdir())
assert records, 'the object cache must have been populated'
for path in records:
    record = path.read_bytes()
    key, checksum, payload = record[:64], record[64:128], record[128:]
    assert len(key) == 64 and hashlib.sha256(payload).hexdigest().encode() == checksum
    count, rest = payload.split(b'\n', 1)
    assert int(count) == 1
    for _ in range(int(count)):
        length, rest = rest.split(b'\n', 1)
        size = int(length)
        assert 0 < size <= len(rest)
        rest = rest[size:]
    assert not rest
    payload += b'unexpected trailing object data'
    path.write_bytes(key + hashlib.sha256(payload).hexdigest().encode() + payload)
rebuilds()
for path in folder.iterdir():
    path.write_bytes(b'corrupt')
rebuilds()
