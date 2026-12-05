from pathlib import Path
import sys


file, before, after = {
    "entry": ("main.gti", "numbers{held, 1}", "numbers{held, 1 + 1}"),
    "overlap": ("storage/src/main.gti", "spare = 2;", "first = 2;"),
    "recover": ("storage/src/main.gti", "first = 2;", "spare = 3;"),
    "region": (
        "storage/src/main.gti",
        "int&<a> first, int&<b> second",
        "int&<b> second, int&<a> first",
    ),
}[sys.argv[1]]
path = Path(file)
source = path.read_text()
assert source.count(before) == 1
path.write_text(source.replace(before, after))
