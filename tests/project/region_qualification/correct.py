from pathlib import Path

source = Path("main.gti")
source.write_text(source.read_text().replace("outlives<b, a>", "outlives<a, b>"))
