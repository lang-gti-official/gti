from pathlib import Path
import sys

*paths, old, new = sys.argv[1:]
path = Path(paths[0] if paths else "src/main.gti")
source = path.read_text()
assert source.count(old) == 1, source.count(old)
path.write_text(source.replace(old, new))
