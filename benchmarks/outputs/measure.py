"""Compare an opt-in tracked data producer to a separate copy step on macOS."""
import concurrent.futures
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time


def prepare(root, count, tracked):
    app, generator = root / "app", root / "encoder"
    app.mkdir(parents=True)
    (generator / "src").mkdir(parents=True)
    names = [f"out/{i:03}.txt" for i in range(count)]
    (generator / "data.txt").write_text("a" * 64)
    (generator / "src/files.gti").write_bytes(Path(__file__).with_name("emit.gti").read_bytes())
    (generator / "gti.toml").write_text('''manifest-version = 1
[package]
name = "encoder"
version = "0.1.0"
[modules]
files = "src/files.gti"
''')
    (app / "main.gti").write_text("int main() { return 0; }\n")
    (app / "gti.toml").write_text('''manifest-version = 1
[package]
name = "sample"
version = "0.1.0"
[targets.demo]
kind = "executable"
root = "main.gti"
''' + (f'''
[build-dependencies]
encoder = {{ path = "../encoder" }}
[outputs.example]
producer = "encoder.files.emit"
targets = ["demo"]
files = {json.dumps(names)}
''' if tracked else ""))
    return app, names


def trial(compiler, root, count, tracked):
    app, names = prepare(root, count, tracked)
    data = root / "encoder/data.txt"

    def measure():
        start = time.monotonic()
        p = subprocess.run(["/usr/bin/time", "-l", compiler, "build", "demo", "--verbose"],
                           cwd=app, capture_output=True, text=True, timeout=120)
        assert p.returncode == 0, (p.stdout, p.stderr)
        if not tracked:
            subprocess.run([sys.executable, __file__, "export", data, app, *names], check=True)
        ms = round(1000 * (time.monotonic() - start), 2)
        rss = int(re.search(r"(\d+)\s+maximum resident set size", p.stderr)[1])
        if tracked:
            current, = app.glob("build/**/.gti-outputs/*/current")
            record = json.loads(current.read_bytes())
            output = current.parent / record["generation"] / "data"
            staged = record["executable"]["length"] + sum(f["length"] for f in record["files"])
        else:
            output, staged = app, count * data.stat().st_size
        assert all((output / name).read_bytes() == data.read_bytes() for name in names)
        return dict(ms=ms, compiler_mib=round(rss / 2**20, 2), payload_bytes=staged,
                    hit="gti: cache hit" in p.stderr)

    record = dict(files=count, tracked=tracked, clean=measure())
    measure()
    record["warm"] = measure()
    data.write_text("b" * 64)
    record["edit"] = measure()
    measure()
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        record["contended"] = list(pool.map(lambda _: measure(), range(2)))
    record["abandoned"] = len(list(app.glob("build/**/.gti-outputs/*/pending-*")))
    assert not record["abandoned"]
    return record


if __name__ == "__main__":
    if sys.argv[1] == "export":
        for name in sys.argv[4:]:
            dest = Path(sys.argv[3]) / name
            dest.parent.mkdir(exist_ok=True)
            # Competing exporters must never expose a truncated file. The
            # standalone baseline replaces each file independently.
            with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as handle:
                handle.write(Path(sys.argv[2]).read_bytes())
            staged = Path(handle.name)
            try:
                staged.replace(dest)
            finally:
                staged.unlink(missing_ok=True)
    else:
        compiler = Path(sys.argv[1]).resolve()
        for count in (1, 64):
            for tracked in (False, True):
                with tempfile.TemporaryDirectory() as folder:
                    print(json.dumps(trial(compiler, Path(folder), count, tracked)), flush=True)
