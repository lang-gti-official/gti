from pathlib import Path

source = Path("src/main.gti")
text = source.read_text()
assert text.count("Names") == 4
# The persistent class key rejects an atom over 65536 bytes. The diagnostic
# inventory must remain unavailable, rather than becoming a known empty set.
source.write_text(text.replace("Names", "X" * 65537))
