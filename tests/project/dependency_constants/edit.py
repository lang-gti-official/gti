import sys
from pathlib import Path

edit = sys.argv[1]
source = Path("../dep/src/api.gti" if edit == "helper" else "src/main.gti")
before, after = {
    "caller": ("auto b = Box(3);", "int extra = 1;\n  auto b = Box(3);"),
    "argument": ("square(4)", "square(7)"),
    "constructor": ("Box(3)", "Box(4)"),
    "helper": ("n + 1", "n + 2"),
}[edit]
text = source.read_text()
assert text.count(before) == 1
text = text.replace(before, after)
if edit == "caller":
    text = text.replace("b.value + 1", "b.value + 1 + extra")
source.write_text(text)
