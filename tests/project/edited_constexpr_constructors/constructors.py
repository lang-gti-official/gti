from pathlib import Path

for row in Path("redone.tsv").read_text().splitlines()[1:]:
    accepted, kind, reason, name, _ = row.split("\t")
    if kind == "constructor":
        print(f"{accepted}: constructor {name}: {reason}")
print("done")
