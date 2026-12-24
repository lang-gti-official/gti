#!/usr/bin/env python3
"""Build the toolchain's package of precompiled standard-library functions.

The package is an ordinary GTI library, cmake/precompiled-stdlib, whose archive
a compatible compiler finds in <output>/packages/<target>/<profile>/std.gtilib.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def publish(contents, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=destination.parent, delete=False) as temp:
        try:
            temp.write(contents)
            temp.close()
            os.chmod(temp.name, 0o644)
            os.replace(temp.name, destination)
        finally:
            Path(temp.name).unlink(missing_ok=True)


def build(compiler, source, output, profile, env=None):
    with tempfile.TemporaryDirectory(prefix="gti-std-package-") as directory:
        package = Path(directory) / "package"
        shutil.copytree(source / "cmake/precompiled-stdlib", package)
        # A build of the toolchain leaves no saved macros in the account.
        env = dict(os.environ if env is None else env, GTI_MACRO_DISABLE_CACHE="1")
        subprocess.run([str(compiler), "build", "--offline", "--profile", profile], cwd=package, env=env, check=True)
        archive, = (package / "build/gti" / profile).glob("*/std.gtilib")
        contents = archive.read_bytes()
        destination = output / "packages" / archive.parent.name / profile / "std.gtilib"
        publish(contents, destination)
        publish((hashlib.sha256(contents).hexdigest() + "\n").encode(),
                destination.with_name(destination.name + ".sha256"))
    return destination


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    for profile in ("dev", "release"):
        build(args.compiler.resolve(), Path(__file__).resolve().parents[1], args.output.resolve(), profile)
