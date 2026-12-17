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
elif sys.argv[1] == "entries":
    # The program calls one of the package's entries and leaves out the rest.
    def entries(path):
        return set(re.findall(rb"__gtilib_module_v1_[0-9a-f]{64}", path.read_bytes()))
    archive, = toolchain.glob("precompiled-stdlib/packages/*/dev/std.gtilib")
    program, = (path for path in Path("build/gti/dev").glob("*/client") if path.is_file())
    offered, kept = entries(archive), entries(program)
    assert offered & kept and offered - kept, (len(offered), len(kept))
elif sys.argv[1] == "stale":
    # The archive of another compiler, which its identity starts with.
    archive, = toolchain.glob("precompiled-stdlib/packages/*/dev/std.gtilib")
    contents = archive.read_bytes()[:-64]
    identity = re.search(rb"[0-9a-f]{64}", contents)
    contents = contents[:identity.start()] + b"0" * 64 + contents[identity.end():]
    contents += hashlib.sha256(contents).hexdigest().encode()
    archive.write_bytes(contents)
    archive.with_name("std.gtilib.sha256").write_text(hashlib.sha256(contents).hexdigest() + "\n")
elif sys.argv[1] == "damage":
    profile = sys.argv[2] if len(sys.argv) > 2 else "dev"
    archive, = toolchain.glob(f"precompiled-stdlib/packages/*/{profile}/std.gtilib")
    contents = bytearray(archive.read_bytes())
    contents[len(contents) // 2] ^= 1
    archive.write_bytes(contents)
else:
    gti = sys.argv[1]
    output = subprocess.run([gti, "build", "--verbose", "--progress", "plain"], capture_output=True, text=True)
    standard = re.search(r"Parsing\s+(\S+)/prelude\.gti", output.stdout + output.stderr)
    shutil.copytree(standard[1], toolchain / "stdlib")
    env = dict(os.environ, GTI_STDLIB_PATH=str(toolchain / "stdlib"))
    for profile in ("dev", "release"):
        subprocess.run([gti, "build", "--profile", profile], cwd="package", env=env, check=True)
        archive, = Path(f"package/build/gti/{profile}").glob("*/std.gtilib")
        installed = toolchain / "precompiled-stdlib/packages" / archive.parent.name / profile
        installed.mkdir(parents=True)
        shutil.copyfile(archive, installed / archive.name)
        (installed / "std.gtilib.sha256").write_text(
            hashlib.sha256(archive.read_bytes()).hexdigest() + "\n")
