from pathlib import Path
import shutil
import sys

if sys.argv[1] == "save":
    executable, = Path("build/gti").glob("release/*/optimized_units")
    shutil.copyfile(executable, "saved")
    shutil.rmtree("build")
elif sys.argv[1] == "compare":
    executable, = Path("build/gti").glob("release/*/optimized_units")
    assert executable.read_bytes() == Path("saved").read_bytes()
else:
    path, old, new = sys.argv[1:]
    source = Path(path).read_text()
    assert source.count(old) == 1, source.count(old)
    Path(path).write_text(source.replace(old, new))
