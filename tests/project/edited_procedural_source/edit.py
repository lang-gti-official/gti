from pathlib import Path

path = Path("main.gti")
text = path.read_text()
assert text.count("px-4") == 1
path.write_text(text.replace("px-4", "px-5"))
