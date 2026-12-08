from pathlib import Path
import sys

path = Path(sys.argv[1])
source = path.read_text()
assert source.count(sys.argv[2]) == 1
path.write_text(source.replace(sys.argv[2], sys.argv[3]))
