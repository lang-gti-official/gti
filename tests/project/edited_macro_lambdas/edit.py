import pathlib
import sys

name, old, new = (text.replace("@@", "\n").replace("@", "\"") for text in sys.argv[1:])
file = pathlib.Path(name)
text = file.read_text()
assert text.count(old) == 1, text.count(old)
file.write_text(text.replace(old, new))
