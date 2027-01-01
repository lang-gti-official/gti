import pathlib
import sys

path = pathlib.Path("src/main.gti")
text = path.read_text()
if sys.argv[1] == "--remove":
    start = text.index("int left(")
    text = text[:start] + text[text.index("int right(") :]
    text = text.replace("left(1) + ", "")
else:
    assert text.count(sys.argv[1]) == 1
    text = text.replace(sys.argv[1], sys.argv[2])
path.write_text(text)
