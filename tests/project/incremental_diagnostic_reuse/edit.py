from pathlib import Path
import sys

name, old, new = {
    "entry": ("main.gti", "return 0;", "return 1;"),
    "body": ("helper.gti", " + ?positive(n)", " - ?positive(n)"),
    "callee": ("helper.gti", "other = 3;", "first = 3;"),
}[sys.argv[1]]
path = Path(name)
source = path.read_text()
assert source.count(old) == 1
path.write_text(source.replace(old, new))
