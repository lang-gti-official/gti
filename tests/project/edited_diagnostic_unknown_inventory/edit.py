from pathlib import Path

source = Path("src/main.gti")
text = source.read_text()
old = "  mut Plain plain{};\n"
assert text.count(old) == 1
new = """  mut Plain plain{};
  mut Slots slots{};
  mut Pass pass{slots};
  bool empty = pass.check();
  pass.commit();
"""
source.write_text(text.replace(old, new, 1))
