import sys
from pathlib import Path

name, before, after = {
    "caller": ("main.gti", "+ 2", "+ 3"),
    "tokens": ("main.gti", "select!({local})", "select!({7})"),
    "helper": ("macro.gti", "return std::syntax::slice(input, uint64_t(1), uint64_t(2));",
               'return std::syntax::literal("29", std::syntax::location(input, uint64_t(1), uint64_t(2)));'),
}[sys.argv[1]]
source = Path(name)
text = source.read_text()
assert text.count(before) == 1
source.write_text(text.replace(before, after))
