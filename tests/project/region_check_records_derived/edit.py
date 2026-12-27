from pathlib import Path
import sys

path = Path("api.gti")
text = path.read_text()
before, after = sys.argv[1:]
assert text.count(before) == 1
path.write_text(text.replace(before, after))
