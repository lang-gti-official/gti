from pathlib import Path

path = Path("src/main.gti")
source = path.read_text()
old = "  InnerPlain extra{};\n  return plain.kind() + outer.kind() + helper(extra.id())"
new = "  return plain.kind() + outer.kind() + helper(0)"
assert source.count(old) == 1, source.count(old)
path.write_text(source.replace(old, new))
