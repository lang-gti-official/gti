from pathlib import Path
import sys

path, old, new = sys.argv[1:]
source = Path(path).read_text()
old = old.replace("@@", "\n")
assert source.count(old) == 1, source.count(old)
Path(path).write_text(source.replace(old, new.replace("@@", "\n")))
