"""Exercise durable exports on the two RFC 0024 applications in disposable trees."""
import concurrent.futures
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

TESTS = Path(__file__).resolve().parent
COMPILER = Path(sys.argv[1]).resolve()


def prepare(folder, pair):
    base = folder / pair
    shutil.copytree(TESTS / "project/declaration_pairs" / pair, base,
                    ignore=shutil.ignore_patterns("build", "gti.lock", "__pycache__"))
    app = base / "app"
    codegen = base / "codegen"
    shutil.copyfile(TESTS / f"fixtures/tracked_outputs/{pair}.gti", codegen / "src/inventory.gti")
    with (codegen / "gti.toml").open("a") as manifest:
        manifest.write('\ninventory = "src/inventory.gti"\n')
    if pair == "remote":
        targets, files = ["desktop", "service"], ["api.json", "ui/components.json"]
        (codegen / "layout.txt").write_text("compact")
    else:
        targets, files = ["hardware", "simulator"], ["channels.json"]
        generator = codegen / "src/generator.gti"
        generator.write_text(generator.read_text().replace('channel != "7"', 'channel != "7" and channel != "8"'))
    with (app / "gti.toml").open("a") as manifest:
        manifest.write(f'''
[outputs.inventory]
producer = "codegen.inventory.emit"
targets = {json.dumps(targets)}
files = {json.dumps(files)}
declaration-generator = "bindings"
''')
    return app


def invoke(app, *args, fails=False):
    p = subprocess.run([COMPILER, *args], cwd=app, capture_output=True, timeout=120)
    assert (p.returncode != 0) == fails and p.returncode >= 0, (args, p.returncode, p.stdout, p.stderr)
    return p.stdout, p.stderr


def build(app, target, *args):
    stdout, log = invoke(app, "build", "--environment", target, "--verbose", *args)
    key = re.search(rb"gti: outputs ([0-9a-f]{64}) ", log)
    assert key, (stdout, log)
    plan = key[1].decode()
    current, = (app / "build").glob(f"**/.gti-outputs/{plan}/current")
    record = json.loads(current.read_bytes())
    assert record["plan"] == plan and record["schema"] == 1
    generation = current.parent / record["generation"]
    executable = generation / "executable"
    assert hashlib.sha256(executable.read_bytes()).hexdigest() == record["executable"]["sha256"]
    data = {}
    for entry in record["files"]:
        name = entry["name"]
        raw, _ = invoke(app, "output", current.parents[2], plan, name)
        assert entry["owner"] == "inventory"
        assert len(raw) == entry["length"] and hashlib.sha256(raw).hexdigest() == entry["sha256"]
        assert raw == (generation / "data" / name).read_bytes()
        data[name] = json.loads(raw)
    return executable, data, current, log


def both(app, left, right):
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        return list(pool.map(lambda target: build(app, target), (left, right)))


def compatible(left, right):
    # Layout is a presentation choice. The component identity and protocol are shared.
    a, b = left["ui/components.json"], right["ui/components.json"]
    return (left["api.json"] == right["api.json"] and
            (a["component"], a["version"]) == (b["component"], b["version"]))


def remote(app):
    (server, api, _, _), (client, desktop, current, _) = both(app, "service", "desktop")
    assert compatible(api, desktop)
    assert api["api.json"]["actions"] == [
        {"route": 3, "name": "get_user", "argument": "int32_t", "result": "Reply"}]
    assert b"SERVICE_PRIVATE_LOOKUP" not in client.read_bytes()
    with subprocess.Popen([server], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as service:
        with subprocess.Popen([client], stdin=service.stdout, stdout=subprocess.PIPE) as ui:
            service.stdout.close()
            frame = ui.stdout.read(3)
            assert frame == b"134"
            service.stdin.write(frame)
            service.stdin.close()
            assert ui.communicate(timeout=15)[0] == b"0\n5\n"
            assert ui.returncode == service.wait(timeout=15) == 0
    before = current.read_bytes()
    invoke(app, "check", "--environment", "desktop")
    assert current.read_bytes() == before
    layout = app.parent / "codegen/layout.txt"
    layout.write_text("invalid")
    _, error = invoke(app, "build", "--environment", "desktop", fails=True)
    assert b"invalid component layout" in error and current.read_bytes() == before, error
    layout.write_text("wide")
    _, wide, _, _ = build(app, "desktop")
    assert wide != desktop and compatible(api, wide)
    source = app / "src/actions.gti"
    source.write_text(source.read_text().replace("server(3)", "server(6)"))
    _, next_api, _, _ = build(app, "service", "--build-report", "report.json")
    assert not compatible(next_api, wide)
    report = json.loads((app / "report.json").read_bytes())
    assert [item["name"] for item in report["outputs"]] == ["api.json", "ui/components.json"]
    assert compatible(next_api, build(app, "desktop")[1])
    print("service/desktop compatible, layout edit accepted, stale route rejected", flush=True)


def device(app):
    (board, hardware, _, _), (sim, simulated, current, _) = both(app, "hardware", "simulator")
    assert hardware == simulated == {"channels.json": {"channels": [7]}}
    assert subprocess.check_output([board]) == b"HARDWARE_DRIVER\n31\n"
    assert subprocess.check_output([sim]) == b"19\n"
    assert b"HARDWARE_DRIVER" not in sim.read_bytes()
    build(app, "simulator")
    _, _, _, log = build(app, "simulator")
    assert b"cache hit" in log, log
    damaged = current.parent / json.loads(current.read_bytes())["generation"] / "data/channels.json"
    damaged.chmod(0o600)
    damaged.write_bytes(b"broken")
    invoke(app, "output", current.parents[2], current.parent.name, "channels.json", fails=True)
    assert build(app, "simulator")[1] == hardware
    source = app / "src/sensors.gti"
    source.write_text(source.read_text().replace("channel(7)", "channel(8)"))
    changed = build(app, "hardware")[1]
    assert changed != simulated and changed == {"channels.json": {"channels": [8]}}
    assert build(app, "simulator")[1] == changed
    print("hardware/simulator matched, cache repaired, stale channel rejected", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        for test in (device, remote):
            test(prepare(Path(folder).resolve(), test.__name__))
