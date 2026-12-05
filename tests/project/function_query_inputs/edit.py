from pathlib import Path
import sys

source = Path("api.gti")
before, after = {
    "constexpr": ("return 3;", "return 5;"),
    "layout": ("mut int payload", "mut int prefix = 48;\n    mut int payload"),
    "overload": ("export struct Record", "export int choose(int value) { return 9; }\nexport struct Record"),
}[sys.argv[1]]
text = source.read_text()
assert text.count(before) == 1
source.write_text(text.replace(before, after))
