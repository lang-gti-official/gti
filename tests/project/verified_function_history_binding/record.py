from hashlib import sha256
from pathlib import Path
import sys


def read_sections(path):
    record = path.read_bytes()
    key, checksum, payload = record[:64], record[64:128], record[128:]
    assert key.decode() == path.name
    assert sha256(payload).hexdigest().encode() == checksum
    count, rest = payload.split(b"\n", 1)
    assert int(count) == 4
    sections = []
    for tag in (b"M", b"H", b"T", b"F"):
        length, rest = rest.split(b"\n", 1)
        size = int(length)
        section, rest = rest[:size], rest[size:]
        assert len(section) == size and section.startswith(tag)
        sections.append(section)
    assert not rest and len(sections[-1]) > 1
    return sections


cache = Path("build/gti/cache/frontend-v3")
saved = Path("reader-key")
if sys.argv[1] == "remember":
    reader, = cache.iterdir()
    saved.write_text(reader.name)
else:
    reader = cache / saved.read_text()
    donor, = [path for path in cache.iterdir() if path != reader]
    sections = read_sections(reader)
    donor_functions = read_sections(donor)[-1]
    assert sections[-1] != donor_functions
    sections[-1] = donor_functions
    payload = b"4\n" + b"".join(str(len(s)).encode() + b"\n" + s for s in sections)
    reader.write_bytes(reader.name.encode() + sha256(payload).hexdigest().encode() + payload)
    main = Path("main.gti")
    source = main.read_text()
    assert source.count("twice(3)") == 1
    main.write_text(source.replace("twice(3)", "twice(4)"))
