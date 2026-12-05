from pathlib import Path
import sys

edit = sys.argv[1]
if edit == "truncate":
    rows = list(Path("build").rglob("frontend-bodies-v1/*"))
    assert rows
    for row in rows:
        row.write_bytes(b"x")
    edit = "again"

name, before, after = {
    "private": ("main", "return 0;", "return 1;"),
    "layout": ("helpers", "mut float x", "mut float pad = 42.0; mut float x"),
    "operator": ("helpers", "return a < b;", "return a > b;"),
    "again": ("main", "return 1;", "return 6;"),
    "ambiguous": ("helpers", "export bool lower(int", "export bool lower<T>(T a, T b) { return false; }\nexport bool lower(int"),
}[edit]
path = Path(name + ".gti")
source = path.read_text()
assert source.count(before) == 1
path.write_text(source.replace(before, after))
