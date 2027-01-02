import sys
from pathlib import Path

edit = sys.argv[1]
source = Path("../dep/src/api.gti" if edit == "helper" else "src/main.gti")
before, after = {
    "remove": ("int local = 23;", "int different = 23;"),
    "move": ("int different = 23;", "int other = 1;\n  int local = 4 + other;"),
    "tamper": ("local = 4", "local = 5"),
    "syntax": ("select!({local})", "select!({9})"),
    "replay": ("select!({9})", "select!({10, 0})"),
    "program": ("select!({10, 0})", "select!({8})"),
    "helper": ("std::syntax::slice(input, uint64_t(1), uint64_t(2))",
               'std::syntax::literal("29", std::syntax::location(input, uint64_t(1), uint64_t(2)))'),
}[edit]
text = source.read_text()
assert text.count(before) == 1
source.write_text(text.replace(before, after))
