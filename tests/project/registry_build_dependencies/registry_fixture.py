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
        self.server.reads.append(self.path)
        parts = urlsplit(self.path).path.strip("/").split("/")
        files = self.server.files
        if parts[:5] == ["api", "v1", "packages", "test", "generic"]:
            name = parts[5]
            if len(parts) == 6:
                if getattr(self.server, "deny_catalog", False):
                    self.reply(401)
                    return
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
        if (self.server.conflict and parts[5] == "gti-tags") or parts[6] in release:
            self.reply(409)
            return
        release[parts[6]] = self.rfile.read(int(self.headers["Content-Length"]))
        self.reply(201)


@contextmanager
def fixture_registry():
    with ThreadingHTTPServer(("127.0.0.1", 0), Registry) as server:
        server.files = {}
        server.reads = []
        server.conflict = False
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


def publish(env, version, punctuation, *options):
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
    run(env, package, "publish", *options)


def check_dual_sources(env, registry):
    # One archive combines an aliased path module with a build-only sibling.
    # Distinct return values prove the consumer cannot see the local copy.
    def library(directory, name, source, dependencies=""):
        (directory / "src").mkdir(parents=True)
        (directory / "gti.toml").write_text(
            f'manifest-version = 1\n[package]\nname = "{name}"\nversion = "1.0.0"\n'
            'description = "Dual source fixture"\nlicense = "MIT"\n'
            '[modules]\nmain = "src/lib.gti"\n'
            f'[targets.{name}]\nkind = "gti-library"\nroot = "src/lib.gti"\n'
            'library-profile = "package"\n' + dependencies)
        (directory / "src/lib.gti").write_text("export module main;\n" + source)
        subprocess.run(["git", "init", "-q"], cwd=directory, check=True)
        subprocess.run(["git", "add", "."], cwd=directory, check=True)

    producer = ROOT / "dual"
    library(producer, "dual", "import nums;\nexport int compute() { return number(); }\n",
            '[dependencies]\nnums = { path = "../numbers", package = "numbers", version = "^1" }\n'
            '[build-dependencies.codegen]\npath = "../codegen-0.1.0"\nversion = "=0.1.0"\n')
    numbers = ROOT / "numbers"
    library(numbers, "numbers", "export int number() { return 11; }\n")
    manifest = producer / "gti.toml"
    original = manifest.read_bytes()
    registry.reads.clear()
    run(env, producer, "check")
    run(env, producer, "publish", "--dry-run")
    assert not registry.reads
    run(env, producer, "publish", expect="GTI-B1711")
    run(env, numbers, "publish")
    (numbers / "src/lib.gti").write_text("export module main;\nexport int number() { return 22; }\n")
    local = numbers / "gti.toml"
    valid = local.read_text()
    local.write_text(valid.replace('"numbers"', '"unrelated"'))
    run(env, producer, "publish", expect="provides 'unrelated'")
    local.write_text(valid)
    release = registry.files["numbers", "1.0.0"]
    archive = release["source.gtipkg"]
    release["source.gtipkg"] = archive + b"damaged"
    run(env, producer, "publish", expect="checksum mismatch")
    assert ("dual", "1.0.0") not in registry.files
    release["source.gtipkg"] = archive
    run(env, producer, "publish")
    assert manifest.read_bytes() == original
    meta = registry.files["dual", "1.0.0"]["package.toml"]
    assert b"[build-dependencies.codegen]" in meta and b"[dependencies.nums]" in meta
    consumer = ROOT / "dualclient"
    consumer.mkdir()
    path = consumer / "gti.toml"
    path.write_text('manifest-version = 1\n[package]\nname = "dualclient"\nversion = "1.0.0"\n'
                    '[dependencies]\ndual = { path = "../dual" }\n'
                    '[targets.client]\nkind = "executable"\nroot = "main.gti"\n')
    (consumer / "main.gti").write_text("import dual;\nint main() { std::println(compute()); return 0; }\n")
    registry.reads.clear()
    assert "22" in run(env, consumer, "run").splitlines()
    assert not registry.reads
    path.write_text(path.read_text().replace('{ path = "../dual" }', '"=1.0.0"'))
    run(env, consumer, "fetch")
    assert "11" in run(env, consumer, "run", "--locked", "--offline").splitlines()


def check_tags(env, registry):
    app = ROOT / "tagged"
    app.mkdir()
    manifest = app / "gti.toml"
    lock = app / "gti.lock"
    manifest.write_text("""manifest-version = 1
[package]
name = "tagged"
version = "1.0.0"
[targets.app]
kind = "executable"
root = "main.gti"
""")
    (app / "main.gti").write_text("int main() { return 0; }\n")
    publish(env, "0.2.0-beta.1", "!", "--tag", "helloworld", "--tag", "Team.Beta")
    run(env, app, "add", "codegen@helloworld")
    assert 'codegen = "helloworld"' in manifest.read_text()
    original = lock.read_text()
    assert 'tags = ["helloworld"]' in original and '0.2.0-beta.1' in original
    publish(env, "0.2.0-beta.2", "?", "--tag", "helloworld")
    tags = run(env, app, "tag", "list", "codegen")
    assert "helloworld 0.2.0-beta.2" in tags and "Team.Beta 0.2.0-beta.1" in tags
    registry.reads.clear()
    run(env, app, "fetch", "--offline")
    run(env, app, "fetch", "--locked")
    run(env, app, "check")
    assert not registry.reads and lock.read_text() == original
    run(env, app, "fetch")
    assert '0.2.0-beta.2' in lock.read_text() and "helloworld" in manifest.read_text()
    run(env, app, "tag", "add", "codegen@0.2.0-beta.1", "helloworld")
    run(env, app, "fetch", "codegen")
    assert lock.read_text() == original
    base = manifest.read_text()
    for version in ["1.0.0", "1.0.1"]:
        folder = ROOT / ("wrapper-" + version)
        (folder / "src").mkdir(parents=True)
        (folder / "gti.toml").write_text(f"""manifest-version = 1
[package]
name = "wrapper"
version = "{version}"
license = "MIT"
description = "Transitive tag"
[dependencies]
codegen = "helloworld"
[modules]
main = "src/wrapper.gti"
""")
        (folder / "src/wrapper.gti").write_text("export module wrapper;\n")
        subprocess.run(["git", "init", "-q"], cwd=folder, check=True)
        subprocess.run(["git", "add", "."], cwd=folder, check=True)
        run(env, folder, "publish", "--tag", "latest-beta")
        if version == "1.0.0":
            run(env, app, "add", "wrapper@latest-beta")
    run(env, app, "tag", "add", "codegen@0.2.0-beta.2", "helloworld")
    registry.reads.clear()
    run(env, app, "fetch", "codegen")
    assert "0.2.0-beta.2" in lock.read_text() and "1.0.0" in lock.read_text()
    assert not any("/wrapper/gti-tags/" in path for path in registry.reads)
    run(env, app, "fetch")
    assert "1.0.1" in lock.read_text()
    manifest.write_text(base)
    run(env, app, "tag", "add", "codegen@0.2.0-beta.1", "helloworld")
    run(env, app, "fetch")
    assert lock.read_text() == original
    run(env, app, "fetch", "missing", expect="GTI-B1710")
    run(env, app, "tag", "add", "codegen@9.9.9", "unknown", expect="GTI-B1711")
    for tag in ("1.0.0", "../bad", "a/b", "a" * 65):
        run(env, app, "tag", "add", "codegen@0.1.0", tag, expect="GTI-B1710")
    manifest.write_text(manifest.read_text().replace("helloworld", "missing"))
    run(env, app, "fetch", "--locked", expect="GTI-B1701")
    run(env, app, "fetch", expect="GTI-B1711")
    assert lock.read_text() == original
    registry.reads.clear()
    run(env, folder, "publish", "--dry-run", "--tag", "trial")
    run(env, folder, "publish", "--tag", "bad/name", expect="GTI-B1710")
    assert not registry.reads
    registry.conflict = True
    run(env, folder, "publish", "--name", "partial", "--tag", "trial",
        expect="gti tag add partial@1.0.1 trial")
    assert "package.toml" in registry.files["partial", "1.0.1"]
    run(env, app, "tag", "add", "codegen@0.1.0", "helloworld", expect="GTI-B1719")
    registry.conflict = False
    assert "helloworld 0.2.0-beta.1" in run(env, app, "tag", "list", "codegen")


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

        # Gitea can require login for catalogues while allowing public files.
        registry.deny_catalog = True
        public = ROOT / "anonymous"
        public.mkdir()
        (public / "gti.toml").write_text('manifest-version = 1\n[package]\nname="anonymous"\nversion="1.0.0"\n')
        anonymous = dict(env, GTI_TEST_REGISTRY_TOKEN="", GTI_PACKAGE_CACHE=str(ROOT / "anon-cache"))
        run(anonymous, public, "add", "codegen@0.1.0")
        run(anonymous, public, "fetch", "--locked", "--offline")
        assert 'version = "0.1.0"' in (public / "gti.lock").read_text()
        run(env, public, "fetch", "codegen", expect="official:codegen")
        run(anonymous, public, "add", "other@1", expect="official:other")
        registry.deny_catalog = False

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

        # Publish a library whose build program imports a registry helper.
        (app / "src").mkdir()
        # Registry sources are immutable. Exercise the helper without writing
        # the generated module into the downloaded package.
        (app / "build.gti").write_text(
            'import codegen;\nimport std.string;\n'
            'int main() { auto generated = codegen::greeting_module("ok"); '
            'return generated.empty() ? 1 : 0; }\n')
        (app / "src/lib.gti").write_text(
            'export module main;\nexport int message() { return 42; }\n')
        path = app / "gti.toml"
        path.write_text(path.read_text().split("[targets.app]")[0] +
                        '[modules]\nmain = "src/lib.gti"\n')
        subprocess.run(["git", "init", "-q"], cwd=app, check=True)
        subprocess.run(["git", "add", "gti.toml", "build.gti", "src"], cwd=app, check=True)
        valid = path.read_text()
        path.write_text(valid.replace('source = "build.gti"', 'command = ["echo"]'))
        run(env, app, "publish", "--publisher", "acme", "--dry-run", expect="Only a GTI build program")
        path.write_text(valid)
        run(env, app, "publish", "--publisher", "acme", "--dry-run")
        run(env, app, "package", "--output", "app.gtipkg")
        run(env, app, "package", "verify", "app.gtipkg")
        run(env, app, "publish")
        release = registry.files["app", "0.1.0"]
        assert b"[build-dependencies.codegen]" in release["package.toml"]
        consumer = ROOT / "consumer"
        consumer.mkdir()
        manifest = consumer / "gti.toml"
        manifest.write_text('manifest-version = 1\n[package]\nname = "consumer"\nversion = "1.0.0"\n'
                            '[dependencies]\napp = "=0.1.0"\n[targets.consumer]\n'
                            'kind = "executable"\nroot = "main.gti"\n')
        source = consumer / "main.gti"
        source.write_text('import app;\nint main() { std::println(message()); return 0; }\n')
        run(env, consumer, "fetch")
        assert "official:codegen@0.1.1" in (consumer / "gti.lock").read_text()
        run(env, consumer, "build", expect="GTI-B2002")
        manifest.write_text(manifest.read_text()+'[build]\nallow-build-scripts = ["app@0.1.0"]\n')
        registry.reads.clear()
        run(env, consumer, "fetch", "--locked", "--offline")
        assert "42" in run(env, consumer, "run", "--offline", "--locked")
        assert not registry.reads
        source.write_text('import codegen;\nint main() { return 0; }\n')
        run(env, consumer, "build", expect="GTI-I0012")
        # Moving a build edge into ordinary metadata must not grant access.
        release["package.toml"] = release["package.toml"].replace(
            b"[build-dependencies.codegen]", b"[dependencies.codegen]")
        (consumer / "gti.lock").unlink()
        run(dict(env, GTI_PACKAGE_CACHE=str(ROOT / "altered")), consumer, "fetch",
            expect="Archive dependencies differ")
        check_dual_sources(env, registry)
        check_tags(env, registry)


if __name__ == "__main__":
    main()
