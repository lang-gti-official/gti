from pathlib import Path
import sys

name, before, after = {
    "private": ("main", "return 0;", "return 1;"),
    "layout": ("item", "int value", "int pad = 42;\n    int value"),
}[sys.argv[1]]
path = Path(name + ".gti")
source = path.read_text()
assert source.count(before) == 1
path.write_text(source.replace(before, after))
