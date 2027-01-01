from pathlib import Path
import sys

for row in Path(sys.argv[1]).read_text().splitlines()[1:]:
    accepted, kind, reason, name, _ = row.split("\t")
    print(f"{accepted} {kind} {name}: {reason}")
