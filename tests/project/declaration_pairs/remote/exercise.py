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


def exchange(server, desktop, *options):
    # The anonymous pipes carry both directions directly between executables.
    # Only the server's launcher controls the authorization policy.
    with subprocess.Popen([server, *options], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as service:
        with subprocess.Popen([desktop], stdin=service.stdout, stdout=subprocess.PIPE) as client:
            service.stdout.close()
            frame = client.stdout.read(3)
            assert frame == b"134", frame
            service.stdin.write(frame)
            service.stdin.close()
            response, _ = client.communicate(timeout=15)
            assert client.returncode == service.wait(timeout=15) == 0
            return response


def run(executable, data=b""):
    return subprocess.check_output([executable], input=data, timeout=15)


def remote(app):
    desktop = build(app, "desktop")
    service = build(app, "service")
    assert b"SERVICE_PRIVATE_LOOKUP" in service.read_bytes()
    assert b"SERVICE_PRIVATE_LOOKUP" not in desktop.read_bytes()
    assert exchange(service, desktop) == b"0\n5\n"
    assert exchange(service, desktop, "deny") == b"1\n0\n"
    assert run(desktop) == b"1342\n0\n"  # request then explicit offline status
    assert run(desktop, b"x9") == b"1344\n0\n"
    for bad in (b"", b"1", b"234", b"13x", b"139"):
        assert run(service, bad) == b"40"
    assert run(service, b"144") == b"30"
    # Publish another action without editing the dispatcher or the client.
    actions = app / "src/actions.gti"
    original = actions.read_text()
    extra = """
[[framework::server(4)]]
export async Reply another(int key) { return Reply(0, key); }
"""
    actions.write_text(original + extra)
    assert run(build(app, "service"), b"144") == b"04"
    assert exchange(service, build(app, "desktop")) == b"0\n5\n"
    actions.write_text(original + extra.replace("server(4)", "server(3)"))
    invoke(app, "check", "service", error="duplicate action route")
    actions.write_text(original + extra.replace("int key", "int& key"))
    invoke(app, "check", "desktop", error="owned int32_t")
    actions.write_text(original)


if __name__ == "__main__":
    remote(pathlib.Path("app"))
    print("service and desktop passed")
