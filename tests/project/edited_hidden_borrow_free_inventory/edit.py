from pathlib import Path

path = Path("src/main.gti")
source = path.read_text()
assert source.count("helper(0)") == 1
path.write_text(source.replace("helper(0)", "helper(1)"))
