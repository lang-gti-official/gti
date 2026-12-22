from pathlib import Path

path = Path("src/main.gti")
source = path.read_text()
old = "int pad() { return 0; }"
assert source.count(old) == 1
path.write_text(source.replace(old, "int pad() {\n  return 0;\n}"))
