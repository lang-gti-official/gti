"""Change one function body without changing its signature."""
from pathlib import Path

path = Path("report.gti")
source = path.read_text()
before = "return shelf::clamp(amount, 0, 4);"
assert source.count(before) == 1
path.write_text(source.replace(before, "return shelf::clamp(amount, 0, 3);"))
