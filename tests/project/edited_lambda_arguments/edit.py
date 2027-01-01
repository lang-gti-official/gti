from pathlib import Path
import sys

path, old, new = sys.argv[1:]
source = Path(path).read_text()
assert source.count(old.replace("|", "\n")) == 1, source.count(old)
Path(path).write_text(source.replace(old.replace("|", "\n"), new.replace("|", "\n")))
