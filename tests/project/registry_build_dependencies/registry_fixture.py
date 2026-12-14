"""Resolve, lock and build with a registry package used only by a build program."""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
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


GTI = str(Path(sys.argv[1]).resolve())
ROOT = Path.cwd()


def run(env, cwd, *args, expect=None):
    result = subprocess.run([GTI, *args], env=env, cwd=cwd, capture_output=True,
                            text=True, timeout=120)
    output = result.stdout + result.stderr
    assert "Internal compiler error" not in output, output
    if expect is None:
        assert result.returncode == 0, (args, output)
    else:
        assert result.returncode != 0 and expect in output, (args, output)
    return output


def publish(env, version, punctuation):
    package = ROOT / ("codegen-" + version)
    (package / "src").mkdir(parents=True)
    (package / "gti.toml").write_text(f"""manifest-version = 1
[package]
name = "codegen"
version = "{version}"
description = "Build dependency fixture"
license = "MIT"
[modules]
codegen = "src/codegen.gti"
[targets.codegen]
kind = "gti-library"
root = "src/codegen.gti"
library-profile = "package"
""")
    (package / "src/codegen.gti").write_text(f"""export module codegen;

import std.string;
import std.string_view;

export namespace codegen {{
    std::string greeting_module(std::string_view text) {{
        mut std::string result{{"export module generated.greeting;\\n\\nimport std.string_view;\\n\\nexport std::string_view greeting() {{ return \\""}};
        result.append(text);
        result.append("{punctuation}\\"; }}\\n");
        return result;
    }}
}}
""")
    subprocess.run(["git", "init", "-q"], cwd=package, check=True)
    subprocess.run(["git", "add", "gti.toml", "src"], cwd=package, check=True)
    run(env, package, "publish")


BUILD = """import codegen;
import std.filesystem;
import std.fstream;
import std.string;
import std.string_view;

expected<void, std::io_errc> write(std::string_view path, std::string& text) {
    mut auto file = ?std::ofstream::open(path);
    file << text.view();
    return file.close();
}

int main() {
    std::filesystem::path generated{"generated"};
    if (!std::filesystem::remove_all(generated)) return 2;
    if (!std::filesystem::create_directory(generated)) return 3;
    auto text = codegen::greeting_module("hello from the registry");
    return write("generated/greeting.gti", text) ? 0 : 4;
}
"""


def main():
    with fixture_registry() as registry:
        config = ROOT / "registries.toml"
        config.write_text('[registries.official]\nbackend = "gitea-generic"\n'
                          f'url = "http://127.0.0.1:{registry.server_port}"\n'
                          'owner = "test"\ntoken-env = "GTI_TEST_REGISTRY_TOKEN"\n')
        env = dict(os.environ, GTI_REGISTRY_CONFIG=str(config),
                   GTI_PACKAGE_CACHE=str(ROOT / "cache"),
                   GTI_TEST_REGISTRY_TOKEN="fixture-secret")
        publish(env, "0.1.0", "!")

        app = ROOT / "app"
        app.mkdir()
        (app / "gti.toml").write_text("""manifest-version = 1
[package]
name = "app"
version = "0.1.0"
description = "Consumer"
license = "MIT"
[package.build-script]
source = "build.gti"
[build-dependencies]
codegen = "^0.1.0"
[targets.app]
kind = "executable"
root = "main.gti"
""")
        (app / "build.gti").write_text(BUILD)
        (app / "main.gti").write_text(
            'import "generated/greeting.gti";\n\n'
            "int main() {\n    std::println(greeting());\n    return 0;\n}\n")

        # Building needs the lock, which fetch writes for build dependencies too.
        run(env, app, "build", expect="gti fetch")
        output = run(env, app, "fetch")
        assert "Locked codegen@0.1.0 registry official" in output, output
        assert "codegen" in (app / "gti.lock").read_text()
        assert "hello from the registry!" in run(env, app, "run")
        run(env, app, "fetch", "--locked")

        # A new compatible release is used once the lock is refreshed, and the
        # build program is rebuilt and rerun for it.
        publish(env, "0.1.1", "?")
        assert "hello from the registry!" in run(env, app, "run")
        (app / "gti.lock").unlink()
        assert "Locked codegen@0.1.1" in run(env, app, "fetch")
        assert "hello from the registry?" in run(env, app, "run")

        # Registry metadata has nowhere to record build dependencies yet.
        subprocess.run(["git", "init", "-q"], cwd=app, check=True)
        subprocess.run(["git", "add", "gti.toml", "build.gti", "main.gti"],
                       cwd=app, check=True)
        run(env, app, "publish", "--dry-run",
            expect="cannot declare [build-dependencies]")


if __name__ == "__main__":
    main()
