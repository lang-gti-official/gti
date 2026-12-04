from pathlib import Path
import sys

file, before, after = {
    "body": ("helper.gti", "return 1;", "return 2;"),
    "rename": ("cases.gti", "original()", "renamed()"),
    "error": ("helper.gti", "return 2;", "return missing_value;"),
}[sys.argv[1]]
path = Path(file)
source = path.read_text()
assert source.count(before) == 1
path.write_text(source.replace(before, after))
