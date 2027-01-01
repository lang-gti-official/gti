from pathlib import Path
import sys

old, new = (text.replace("@@", "\n") for text in sys.argv[1:])
path = Path("src/main.gti")
source = path.read_text()
assert source.count(old) == 1, source.count(old)
path.write_text(source.replace(old, new))
