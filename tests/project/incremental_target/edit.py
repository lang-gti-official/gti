from pathlib import Path
import sys

file, old, new = {
    "private": ("box.gti", "^ uint64_t(1)", "^ uint64_t(3)"),
    "layout": ("box.gti", "uint64_t value_", "uint64_t pad_ = 11;\n    uint64_t value_"),
    "header": ("left.h", "LEFT 4", "LEFT 1"),
}[sys.argv[1]]
path = Path(file)
source = path.read_text()
assert source.count(old) == 1
path.write_text(source.replace(old, new))
