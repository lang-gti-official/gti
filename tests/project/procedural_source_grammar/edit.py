from pathlib import Path
import sys

if sys.argv[1] == "switch":
    replacement = Path("other.gti").read_text().replace("module other", "module library")
    Path("library.gti").write_text(replacement.replace('"6"', '"5"'))
else:
    bridge = Path("bridge.gti")
    bridge.write_text(bridge.read_text().replace("library.gti", "other.gti"))
