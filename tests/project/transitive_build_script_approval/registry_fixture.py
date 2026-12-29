"""Use a loopback source registry and a terminal to exercise package approvals."""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import errno
import json
import os
from pathlib import Path
import pty
import re
import select
import shutil
import subprocess
import sys
import threading
import time
from urllib.parse import urlsplit


class Registry(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, data=b""):
        self.send_response(status)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        parts = urlsplit(self.path).path.strip("/").split("/")
        files = self.server.files
        if parts[:5] == ["api", "v1", "packages", "test", "generic"]:
            name = parts[5]
            if len(parts) == 6:
                versions = [{"version": version} for package, version in files
                            if package == name]
                self.reply(200, json.dumps(versions).encode())
                return
            if len(parts) == 8 and parts[7] == "files":
                release = files.get((name, parts[6]))
                if release:
                    self.reply(200, json.dumps([{"name": key} for key in release]).encode())
                    return
        if parts[:4] == ["api", "packages", "test", "generic"] and len(parts) == 7:
            release = files.get(tuple(parts[4:6]), {})
            if parts[6] in release:
                self.reply(200, release[parts[6]])
                return
        self.reply(404)

    def do_PUT(self):
        parts = urlsplit(self.path).path.strip("/").split("/")
        if parts[:4] != ["api", "packages", "test", "generic"] or len(parts) != 7:
            self.reply(404)
            return
        release = self.server.files.setdefault(tuple(parts[4:6]), {})
        release[parts[6]] = self.rfile.read(int(self.headers["Content-Length"]))
        self.reply(201)


@contextmanager
def fixture_registry():
    with ThreadingHTTPServer(("127.0.0.1", 0), Registry) as server:
        server.files = {}
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            yield server
        finally:
            server.shutdown()
            worker.join()


PROMPT = b"Approve for this project? [y/N]"
GTI = str(Path(sys.argv[1]).resolve())
ROOT = Path.cwd()
# Use the transcript runner's time scale for nested GTI invocations.
COMMAND_TIMEOUT = 30 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
MANIFEST = """# Keep this consumer comment.
manifest-version = 1
build = { allow-build-scripts = ["unrelated@1.0.0"] } # Keep this build comment.
[package]
name = "consumer"
version = "1.0.0"
[targets.app]
kind = "executable"
root = "main.gti"
"""


def run(env, cwd, *args, expect=None, terminal=None, input_text=""):
    command = [GTI, *args]
    if terminal is None:
        result = subprocess.run(command, env=env, cwd=cwd, capture_output=True,
                                input=input_text, text=True, timeout=COMMAND_TIMEOUT)
        code, output = result.returncode, result.stdout + result.stderr
        assert PROMPT.decode() not in output, output
    else:
        master, slave = pty.openpty()
        try:
            with subprocess.Popen(command, env=env, cwd=cwd, stdin=slave,
                                  stdout=slave, stderr=slave) as process:
                os.close(slave)
                slave = None
                data = bytearray()
                replied = False
                deadline = time.monotonic() + COMMAND_TIMEOUT
                try:
                    while True:
                        remaining = max(0, deadline - time.monotonic())
                        if not select.select([master], [], [], remaining)[0]:
                            raise AssertionError(f"Timed out running {args}: {data!r}")
                        try:
                            chunk = os.read(master, 4096)
                        except OSError as error:
                            if error.errno != errno.EIO:
                                raise
                            break
                        if not chunk:
                            break
                        data.extend(chunk)
                        if not replied and PROMPT in data:
                            os.write(master, terminal.encode() + b"\n")
                            replied = True
                    code = process.wait(timeout=5)
                finally:
                    if process.poll() is None:
                        process.kill()
                output = data.decode(errors="replace")
                assert replied, output
        finally:
            if slave is not None:
                os.close(slave)
            os.close(master)
    assert "Internal compiler error" not in output, output
    if expect is None:
        assert code == 0, (args, output)
    else:
        assert code != 0 and expect in output, (args, code, output)
    return output


def publish(env, name, version, dependency=None, script_suffix=None):
    package = ROOT / ("producer-" + name)
    package.mkdir(exist_ok=True)
    manifest = f"""manifest-version = 1
[package]
name = "{name}"
version = "{version}"
description = "Build script approval fixture"
license = "MIT"
[modules]
unit = "src/unit.gti"
"""
    if script_suffix is not None:
        manifest += ('[package.build-script]\ncommand = ["python3", "build.py"]\n'
                     'inputs = ["build.py"]\n')
        (package / "build.py").write_text(
            'import os\n'
            'with open(os.environ["APPROVAL_SCRIPT_LOG"], "a") as marker:\n'
            f'    marker.write("{version} {script_suffix}\\n")\n')
    if name == "generator":
        manifest += '[package.build-script]\nsource = "src/build.gti"\n'
        (package / "src").mkdir(exist_ok=True)
        (package / "src/build.gti").write_text('import helper.unit;\nint main() { return 0; }\n')
        manifest += '[build-dependencies]\nhelper = "^1.0.0"\n'
    if dependency:
        manifest += "\n[dependencies]\n" + dependency + "\n"
    if name == "casement":
        # Dependency manifests cannot grant approval on the consumer's behalf.
        manifest += '\n[build]\nallow-build-scripts = ["gti-glfw@0.2.0"]\n'
    (package / "gti.toml").write_text(manifest)
    (package / "src").mkdir(exist_ok=True)
    (package / "src/unit.gti").write_text("export module unit;\n")
    subprocess.run(["git", "init", "-q"], cwd=package, check=True)
    subprocess.run(["git", "add", "gti.toml", "src",
                    *(["build.py"] if script_suffix is not None else [])],
                   cwd=package, check=True)
    run(env, package, "publish")


def main():
    with fixture_registry() as registry:
        config = ROOT / "registries.toml"
        config.write_text('[registries.official]\nbackend = "gitea-generic"\n'
                          f'url = "http://127.0.0.1:{registry.server_port}"\n'
                          'owner = "test"\ntoken-env = "GTI_TEST_REGISTRY_TOKEN"\n')
        marker = ROOT / "script-log"
        env = dict(os.environ, GTI_REGISTRY_CONFIG=str(config),
                   GTI_PACKAGE_CACHE=str(ROOT / "cache"),
                   GTI_TEST_REGISTRY_TOKEN="fixture-secret",
                   APPROVAL_SCRIPT_LOG=str(marker))
        publish(env, "gti-glfw", "0.2.0", script_suffix="original")
        publish(env, "casement", "0.1.0",
                'glfw = { package = "gti-glfw", version = "^0.2.0" }')
        publish(env, "glazier", "0.1.0", 'casement = "^0.1.0"')

        # A fresh approval persists with the newly added direct dependency.
        direct = ROOT / "direct"
        direct.mkdir()
        (direct / "gti.toml").write_text(
            MANIFEST.replace('build = { allow-build-scripts = ["unrelated@1.0.0"] } # Keep this build comment.\n', '')
            + '\n[build] # Keep this header comment.\n')
        (direct / "main.gti").write_text("int main() { return 0; }\n")
        output = run(env, direct, "add", "casement", terminal="y")
        assert "casement@0.1.0" in output and "gti-glfw@0.2.0" in output, output
        assert '[build] # Keep this header comment.\nallow-transitive-build-scripts' in (
            direct / "gti.toml").read_text()
        assert not marker.exists()

        app = ROOT / "app"
        app.mkdir()
        manifest = app / "gti.toml"
        manifest.write_text(MANIFEST)
        (app / "main.gti").write_text("int main() { return 0; }\n")
        run(env, app, "add", "glazier", input_text="y\n")
        unapproved = manifest.read_text()
        assert "allow-transitive-build-scripts" not in unapproved
        run(env, app, "build", expect="GTI-B2002")
        output = run(env, app, "add", "glazier", terminal="")
        assert "glazier@0.1.0" in output and "gti-glfw@0.2.0" in output, output
        assert manifest.read_text() == unapproved
        assert not marker.exists()

        manifest.write_text(unapproved.replace("unrelated@1.0.0", "gti-glfw@0.2.0"))
        run(env, app, "check")
        assert not marker.exists()
        manifest.write_text(unapproved)

        lock = app / "gti.lock"
        original_lock = lock.read_bytes()
        run(env, app, "add", "glazier", terminal="yes")
        approved = manifest.read_text()
        assert "allow-transitive-build-scripts" in approved
        assert '# Keep this consumer comment.' in approved
        assert '# Keep this build comment.' in approved
        assert 'allow-build-scripts = ["unrelated@1.0.0"]' in approved
        assert lock.read_bytes() == original_lock
        assert not marker.exists()

        clone = ROOT / "clone"
        clone.mkdir()
        for filename in ("gti.toml", "gti.lock", "main.gti"):
            shutil.copyfile(app / filename, clone / filename)
        clone_env = dict(env, GTI_PACKAGE_CACHE=str(ROOT / "clone-cache"))
        run(clone_env, clone, "fetch", "--locked")
        run(clone_env, clone, "build")
        assert marker.read_text() == "0.2.0 original\n"

        publish(env, "gti-glfw", "0.2.1", script_suffix="updated")
        lock.unlink()
        output = run(env, app, "fetch")
        assert "through 'glazier' require approval" in output, output
        run(env, app, "build", expect="GTI-B2002")
        assert marker.read_text() == "0.2.0 original\n"
        output = run(env, app, "add", "glazier", terminal="y")
        assert "Previously approved" in output, output
        assert "gti-glfw@0.2.0" in output and "gti-glfw@0.2.1" in output, output
        run(env, app, "build")
        assert marker.read_text() == "0.2.0 original\n0.2.1 updated\n"

        # Same name and version, different archive and metadata bytes.
        del registry.files[("gti-glfw", "0.2.1")]
        publish(env, "gti-glfw", "0.2.1", script_suffix="replaced")
        lock.unlink()
        fresh_env = dict(env, GTI_PACKAGE_CACHE=str(ROOT / "replacement-cache"))
        run(fresh_env, app, "fetch")
        run(fresh_env, app, "build", expect="GTI-B2002")
        assert marker.read_text() == "0.2.0 original\n0.2.1 updated\n"
        output = run(fresh_env, app, "add", "glazier", terminal="y")
        pins = [line.strip() for line in output.splitlines()
                if line.startswith("  gti-glfw@0.2.1")]
        assert len(pins) == 2 and pins[0] != pins[1], output
        run(fresh_env, app, "build")
        assert marker.read_text().endswith("0.2.1 replaced\n")

        # A new release of the direct dependency that runs no new or changed
        # script keeps its approval. The build accepts it as recorded, and
        # fetch records the newly locked release without asking.
        publish(env, "glazier", "0.1.1", 'casement = "^0.1.0"')
        recorded = manifest.read_text()
        assert "glazier@0.1.0" in recorded and "glazier@0.1.1" not in recorded
        lock.unlink()
        output = run(fresh_env, app, "fetch")
        assert "Locked glazier@0.1.1" in output, output
        assert "Kept the build-script approval for 'glazier'" in output, output
        carried = manifest.read_text()
        assert "glazier@0.1.1" in carried and "glazier@0.1.0" not in carried
        # Only the recorded source of the direct dependency changes.
        requester = re.compile(r"glazier@0\.1\.[01] [^'\"]*")
        assert requester.sub("", carried) == requester.sub("", recorded), carried
        manifest.write_text(recorded)
        run(fresh_env, app, "build")
        run(fresh_env, app, "fetch", "--locked")
        assert manifest.read_text() == recorded
        output = run(fresh_env, app, "fetch")
        assert "gti.lock is up to date" in output, output
        assert manifest.read_text() == carried

        # Fetch offers a changed script for review in a terminal.
        publish(env, "gti-glfw", "0.2.2", script_suffix="fetched")
        lock.unlink()
        output = run(fresh_env, app, "fetch", terminal="y")
        assert "Previously approved" in output, output
        assert "gti-glfw@0.2.1" in output and "gti-glfw@0.2.2" in output, output
        assert "Approved the resolved scripts requested through 'glazier'" in output
        run(fresh_env, app, "build")
        assert marker.read_text().endswith("0.2.2 fetched\n")

        # An unchanged script can import different host code after re-locking.
        publish(env, "helper", "1.0.0")
        publish(env, "generator", "1.0.0")
        run(fresh_env, app, "add", "generator", terminal="y")
        assert "helper@1.0.0" in manifest.read_text()
        publish(env, "helper", "1.0.1")
        lock.unlink()
        run(fresh_env, app, "fetch")
        run(fresh_env, app, "build", expect="GTI-B2002")
        output = run(fresh_env, app, "fetch", terminal="y")
        assert "helper@1.0.0" in output and "helper@1.0.1" in output, output
        run(fresh_env, app, "build")


if __name__ == "__main__":
    main()
