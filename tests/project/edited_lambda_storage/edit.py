from pathlib import Path
import sys

path = Path("src/main.gti")
old, new = sys.argv[1:]
source = path.read_text()
assert source.count(old) == 1, source.count(old)
path.write_text(source.replace(old, new))
