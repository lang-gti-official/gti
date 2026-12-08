"""Change one fact about the library that a caller can see."""
from pathlib import Path
from shutil import copy
from sys import argv

edits = {
    "constructor_storage": (
        ": value(checked(value)) {}",
        ": value(checked(value)) { total += 1; }",
    ),
    "destructor_storage": (
        "this.value = checked(this.value);",
        "total += checked(this.value);",
    ),
    "unsafe": ("        Gauge(int value)", "        unsafe Gauge(int value)"),
    "text": (": size(measured(text)) {}", ": text(text), size(measured(text)) {}"),
    "kept": ('this, "kept")', "this, value)"),
    "reference": (
        "Counted(int& source) : size(checked(source)) {}",
        "int& source;\n        Counted(int& source) : size(checked(source)), source(source) {}",
    ),
}
library = Path("lib/src/lib.gti")
copy("library.gti", library)
if argv[1] in edits:
    old, new = edits[argv[1]]
    text = library.read_text()
    assert old in text
    library.write_text(text.replace(old, new))
