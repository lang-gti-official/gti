"""Keep destructive generator and peer checks in isolated fixture copies."""
import pathlib
import shutil
import subprocess
import sys
import tempfile


def main():
    compiler = pathlib.Path(sys.argv[1]).resolve()
    fixture = pathlib.Path(__file__).resolve().parent / "project/declaration_pairs" / sys.argv[2]
    with tempfile.TemporaryDirectory() as root:
        work = shutil.copytree(fixture, pathlib.Path(root) / fixture.name,
                               ignore=shutil.ignore_patterns("build", "gti.lock", "__pycache__"))
        subprocess.run([sys.executable, sys.argv[3], compiler], cwd=work, check=True)


if __name__ == "__main__":
    main()
