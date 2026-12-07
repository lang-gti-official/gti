"""Give the tests a toolchain directory with its own standard library and package."""
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

toolchain = Path("toolchain").resolve()
if sys.argv[1] == "edit":
    # The same program text, but not the text that the package was built from.
    with (toolchain / "stdlib/std/vector.gti").open("a") as source:
        source.write("// edited\n")
elif sys.argv[1] == "restore":
    path = toolchain / "stdlib/std/vector.gti"
    path.write_text(path.read_text().replace("// edited\n", ""))
elif sys.argv[1] == "damage":
    archive, = toolchain.glob("precompiled-stdlib/packages/*/dev/std.gtilib")
    contents = bytearray(archive.read_bytes())
    contents[len(contents) // 2] ^= 1
    archive.write_bytes(contents)
else:
    gti = sys.argv[1]
    output = subprocess.run([gti, "build", "--verbose", "--progress", "plain"], capture_output=True, text=True)
    standard = re.search(r"Parsing\s+(\S+)/prelude\.gti", output.stdout + output.stderr)
    shutil.copytree(standard[1], toolchain / "stdlib")
    env = dict(os.environ, GTI_STDLIB_PATH=str(toolchain / "stdlib"))
    subprocess.run([gti, "build"], cwd="package", env=env, check=True)
    archive, = Path("package/build/gti/dev").glob("*/std.gtilib")
    installed = toolchain / "precompiled-stdlib/packages" / archive.parent.name / "dev"
    installed.mkdir(parents=True)
    shutil.copyfile(archive, installed / archive.name)
    (installed / "std.gtilib.sha256").write_text(
        hashlib.sha256(archive.read_bytes()).hexdigest() + "\n")
