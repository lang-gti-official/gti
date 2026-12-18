from pathlib import Path
import sys

source = Path("src/main.gti")
if sys.argv[1] == "fill":
    calls = "".join(f"  total += select!({{{i}}});\n" for i in range(256))
    source.write_text("import ui;\nint total_values() {\n  mut int total = 0;\n" +
                      calls + "  return total;\n}\n" +
                      "int main() { return total_values() - 32640 + wrap!({7}); }\n")
    sys.exit(0)

before, after = {
    "last": ("wrap!({7})", "wrap!({8})"),
    "many": ("wrap!({local})", "wrap!({3}) + wrap!({4}) + select!({local})"),
    "again": ("wrap!({3}) + wrap!({4}) + select!({local})",
              "wrap!({local}) + wrap!({6}) + select!({8})"),
    "pause": ("wrap!({local}) + wrap!({6}) + select!({8})",
              "select!({1}) + select!({2}) + extra!({3})"),
    "resume": ("select!({1}) + select!({2}) + extra!({3})",
               "wrap!({local}) + extra!({1}) + wrap!({5}) + extra!({8})"),
    "missing": ("int local", "int other"),
}[sys.argv[1]]
text = source.read_text()
assert text.count(before) == 1
source.write_text(text.replace(before, after))
