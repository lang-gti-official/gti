from pathlib import Path
import sys

source = Path("src/main.gti")
before, after = {
    "many": ("wrap!({local})", "wrap!({3}) + wrap!({4}) + select!({local})"),
    "again": ("wrap!({3}) + wrap!({4}) + select!({local})",
              "wrap!({local}) + wrap!({6}) + select!({8})"),
    "missing": ("int local", "int other"),
}[sys.argv[1]]
text = source.read_text()
assert text.count(before) == 1
source.write_text(text.replace(before, after))
