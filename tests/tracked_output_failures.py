"""Real compiler and linker failures must preserve the last readable data set."""
import json
import os
import subprocess
import time
from pathlib import Path
import shutil
import tempfile

from tracked_output_pairs import COMPILER, TESTS, build, invoke, prepare


def plain(folder):
    app = prepare(folder, "device")
    codegen = app.parent / "codegen"
    source = codegen / "src/inventory.gti"
    producer = (TESTS.parent / "benchmarks/outputs/emit.gti").read_text().replace(
        "export module files;", "export module inventory;")
    source.write_text(producer)
    (app / "src/demo.gti").write_text("int main() { return 0; }\n")
    (app / "legacy.c").write_text("int native_helper(void) { return 1; }\n")
    (app / "gti.toml").write_text('''manifest-version = 1
[package]
name = "demo"
version = "0.1.0"
[package.native]
c-sources = ["legacy.c"]
[build-dependencies]
codegen = { path = "../codegen" }
[targets.demo]
kind = "executable"
root = "src/demo.gti"
environment = "demo"
[environments.demo]
target = "demo"
[outputs.inventory]
producer = "codegen.inventory.emit"
targets = ["demo"]
files = ["channels.json"]
''')
    (codegen / "data.txt").write_text("[1]")
    _, values, current, _ = build(app, "demo", "--build-report", "report.json")
    assert values == {"channels.json": [1]}
    before = current.read_bytes()
    invoke(app, "verify", "--build-report", "report.json")
    assert current.read_bytes() == before
    record = json.loads(before)
    assert str(folder) not in before.decode()
    return app, source, current, record


def failures(folder):
    app, source, current, first = plain(folder / "a")
    _, _, _, second = plain(folder / "b")
    for key in ("plan", "effective_plan", "toolchain", "producers", "files"):
        assert first[key] == second[key], (key, first[key], second[key])
    print("two clean roots produced identical data and identities", flush=True)
    before = current.read_bytes()
    producer = source.read_text()
    for wrong in (producer.replace("i = 1u64", "i = 9u64"),
                  producer.replace("std::syntax::slice(names, i, i + 1u64)",
                                   'std::syntax::string_literal("other.json", at)'),
                  producer.replace('read("data.txt")', 'read("absent.txt")')):
        assert wrong != producer
        source.write_text(wrong)
        _, error = invoke(app, "build", "demo", fails=True)
        assert b"error[" in error and b"gti.toml" in error, error
        assert current.read_bytes() == before
    source.write_text(producer.replace('definition().read("data.txt")', 'caller().read("build/gti/check.json")'))
    _, error = invoke(app, "check", "demo", fails=True)
    assert b"output tree" in error, error
    assert current.read_bytes() == before
    source.write_text(producer)
    (app.parent / "codegen/data.txt").write_text("[2]")
    (app / "invalid-report").mkdir()
    invoke(app, "build", "demo", "--build-report", "invalid-report", fails=True)
    assert current.read_bytes() == before
    invoke(app, "build", "demo", "--build-report", current, fails=True)
    assert current.read_bytes() == before
    linker = app / "linker"
    compiler = shutil.which("clang++") or shutil.which("c++")
    assert compiler
    linker.write_text("""#!/bin/sh
for arg in "$@"; do
  case "$arg" in
    */demo) touch link-interrupted; kill -KILL $$ ;;
  esac
done
exec """ + json.dumps(compiler) + ' "$@"\n')
    linker.chmod(0o700)
    _, error = invoke(app, "build", "demo", "--no-cache", "--cxx", linker, fails=True)
    assert (app / "link-interrupted").exists(), error
    retained, = app.glob("build/**/.gti-intermediate/demo.gti.o")
    assert retained.stat().st_size > 0
    assert current.read_bytes() == before
    assert build(app, "demo")[1] == {"channels.json": [2]}
    print("producer, report and link failures preserved the previous generation", flush=True)


def partial(folder):
    app = prepare(folder, "device")
    source = app / "src/simulator.gti"
    source.write_text(source.read_text().replace("sample()", "missing_sample()"))
    out, error = invoke(app, "build", "--all", fails=True)
    assert b"Built hardware" in out and b"simulator" in error and b"Built 2 targets" not in out, (out, error)
    only, = app.glob("build/**/.gti-outputs/*/current")
    assert json.loads(only.read_bytes())["files"][0]["name"] == "channels.json"
    print("build --all retained the successful plan and reported the failing target", flush=True)



def competing(folder):
    # Pause both links after compilation. Neither may consume the other
    # invocation's objects, even when the conventional destination is shared.
    app = prepare(folder, "device")
    compiler = shutil.which("clang++") or shutil.which("c++")
    assert compiler
    linker = app / "barrier"
    linker.write_text("""#!/bin/sh
case "$*" in
  *hardware.gti.o*)
    touch "ready-$ROUND"
    i=0
    while [ ! -f "go-$ROUND" ]; do
      i=$((i+1))
      [ "$i" -lt 600 ] || exit 98
      sleep 0.1
    done ;;
esac
exec """ + json.dumps(compiler) + ' "$@"\n')
    linker.chmod(0o700)
    children = []
    try:
        for index in (1, 2):
            child = subprocess.Popen(
                [COMPILER, "build", "hardware", "--cxx", linker, "--codegen-units", "1"],
                cwd=app, env=dict(os.environ, ROUND=str(index)))
            children.append(child)
            deadline = time.monotonic() + 45
            while not (app / f"ready-{index}").exists():
                assert child.poll() is None and time.monotonic() < deadline
                time.sleep(.05)
            if index == 1:
                source = app / "src/sensors.gti"
                source.write_text(source.read_text().replace("channel(7)", "channel(8)")
                                  .replace("return 31;", "return 45;"))
        for index, child in enumerate(children, 1):
            (app / f"go-{index}").touch()
            assert child.wait(timeout=30) == 0
            current, = app.glob("build/**/.gti-outputs/*/current")
            folder = current.parent / json.loads(current.read_bytes())["generation"]
            inventory = json.loads((folder / "data/channels.json").read_bytes())
            assert inventory == {"channels": [6 + index]}, inventory
            reading = subprocess.check_output([folder / "executable"]).splitlines()[-1]
            assert reading == (b"31" if index == 1 else b"45"), reading
    finally:
        for index, child in enumerate(children, 1):
            (app / f"go-{index}").touch(exist_ok=True)
            child.wait(timeout=30)
    print("competing links each published their own checked channel and executable", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp).resolve()
        failures(base)
        partial(base)
        competing(base / "race")
