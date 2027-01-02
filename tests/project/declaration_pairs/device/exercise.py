"""Run in the transcript's disposable copy. No shell, network or device access."""
import pathlib
import subprocess
import sys

compiler = pathlib.Path(sys.argv[1]).resolve()


def invoke(app, *args, error=None):
    result = subprocess.run([compiler, *args], cwd=app, capture_output=True, text=True)
    log = result.stdout + result.stderr
    assert result.returncode == (65 if error else 0), (args, result.returncode, log)
    if error:
        assert error in log, (error, log)
    return log


def build(app, name):
    invoke(app, "build", "--environment", name)
    binary, = (p for p in (app / "build/gti/dev").rglob(name) if p.is_file())
    return binary


def run(executable, data=b""):
    return subprocess.check_output([executable], input=data, timeout=15)


def device(app):
    simulator = build(app, "simulator")
    hardware = build(app, "hardware")
    assert run(hardware) == b"HARDWARE_DRIVER\n31\n"
    assert b"HARDWARE_DRIVER" not in simulator.read_bytes()
    assert run(simulator) == b"19\n"
    # Allow the first build to learn the macro input set.
    build(app, "simulator")
    assert "cache hit" in invoke(app, "build", "--environment", "simulator", "--verbose")
    fixture = app.parent / "codegen/temperature.txt"
    fixture.write_text("26")
    assert run(build(app, "simulator")) == b"26\n"
    assert "cache hit" in invoke(app, "build", "--environment", "hardware", "--verbose")
    assert run(hardware) == b"HARDWARE_DRIVER\n31\n"
    fixture.write_text("xx")
    invoke(app, "build", "simulator", error="invalid reading")
    fixture.write_text("19")
    generator = app.parent / "codegen/src/generator.gti"
    text = generator.read_text()
    generator.write_text(text.replace('body.append("; }")', 'body.append(" + 1; }")'))
    assert run(build(app, "simulator")) == b"20\n"
    generator.write_text(text)
    source = app / "src/sensors.gti"
    original = source.read_text()
    source.write_text(original.replace("channel(7)", "channel(8)"))
    invoke(app, "check", "simulator", error="unsupported channel")
    source.write_text(original)


if __name__ == "__main__":
    device(pathlib.Path("app"))
    print("hardware and simulator passed")
