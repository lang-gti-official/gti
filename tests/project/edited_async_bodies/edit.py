from pathlib import Path
import sys

action = sys.argv[1]
if action == "damage":
    (record,) = Path("build/gti/cache/records-v1").iterdir()
    data = bytearray(record.read_bytes())
    data[len(data) // 2] ^= 1
    record.write_bytes(data)
else:
    old, new = (text.replace("~", "\n") for text in sys.argv[2:])
    path = Path(action)
    source = path.read_text()
    assert source.count(old) == 1, source.count(old)
    path.write_text(source.replace(old, new))
