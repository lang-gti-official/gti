from pathlib import Path
import sys

args = sys.argv[1:]
path = Path("src/main.gti")
if len(args) == 3:
    path = Path(args.pop(0))
old, new = (text.replace("@@", "\n") for text in args)
source = path.read_text()
assert source.count(old) == 1, source.count(old)
path.write_text(source.replace(old, new))
