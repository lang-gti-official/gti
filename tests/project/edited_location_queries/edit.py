from pathlib import Path
import sys

edits = {
    "pad": ("int pad() { return 0; }", "int pad() {\n  return 0;\n}"),
    "unused": ("  int found = 0;", "  int found = 1;"),
    "use": ("  return 3;", "  return unused();"),
    "unuse": ("  return unused();", "  return 4;"),
    "again": ("  return 4;", "  return unused();"),
    "more": ("  return 0;", "  int none = 0;\n  return none;"),
    "leave": (" + below(marker);", ";"),
}
path = Path("src/main.gti")
source = path.read_text()
old, new = edits[sys.argv[1] if len(sys.argv) > 1 else "pad"]
assert source.count(old) == 1
path.write_text(source.replace(old, new))
