#!/usr/bin/env python3
"""gti_lsp runs macros natively, and an editor never pays for it.

usage: check.py GTI, whose directory has gti_lsp

Against the real server and its workers: the engine is native by default; a
macro native code refuses and a lost worker are diagnostics, after which the
next edit works; a result of a replaced version is never published; nothing is
saved while an open document differs from its file;
and no worker or temporary file outlives the server, however it ends.

A server that enforces the lifetime check (GTI_NATIVE_BORROW_CHECK=1) behaves the
same, but saves and reuses no proof: it judges a macro again for each edit.
"""
import json
import os
from pathlib import Path
import pwd
import re
import secrets
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time

LSP = str(Path(sys.argv[1]).resolve().with_name("gti_lsp"))
SCALE = max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
ENFORCING = os.environ.get("GTI_NATIVE_BORROW_CHECK") != "0"
HOME = Path(pwd.getpwuid(os.geteuid()).pw_dir)
MACRO = '''import "library.gti";
int main() { int value = choose!({%d}); return value%s; }
'''
LIBRARY = '''export module library;
import std.syntax;
import std.string_view;
constexpr int helper(int start) { mut int k = start; for (mut int i = 0; i < 3; i++) k = k + 1; %s return k; }
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  if (helper(%d) > 0) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong");
}
'''
# No native form, as in tests/project/procedural_refusal_reported.
GAP = 'if (k == -5) { std::string_view b = (k = 1, "abc"); return int(b.size()); }'


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False


class Server:
    def __init__(self, root, namespace, engine=None, **settings):
        self.root = root
        self.temporary = Path(tempfile.mkdtemp(dir=root, prefix="tmp-"))
        self.log = self.temporary / "server.log"
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("GTI_MACRO_", "GTI_TEST_PROCEDURAL", "GTI_COMPILER_VALIDATION"))}
        env.update(GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_CACHE_NAMESPACE=namespace,
                   TMPDIR=str(self.temporary), **settings)
        if engine is not None:
            env["GTI_MACRO_ENGINE"] = engine
        self.process = subprocess.Popen([LSP], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=self.log.open("w"), env=env, cwd=root)
        self.buffer, self.messages, self.versions = b"", [], {}
        self.send(id=1, method="initialize", params={"rootUri": root.as_uri(), "capabilities": {}})
        self.wait(lambda m: m.get("id") == 1)
        self.send(method="initialized", params={})

    def send(self, **message):
        body = json.dumps({"jsonrpc": "2.0", **message}).encode()
        self.process.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.process.stdin.flush()

    def pump(self, timeout=0.05):
        if not select.select([self.process.stdout], [], [], timeout)[0]:
            return
        chunk = os.read(self.process.stdout.fileno(), 65536)
        assert chunk, "the server ended\n" + self.text()[-4000:]
        self.buffer += chunk
        while (end := self.buffer.find(b"\r\n\r\n")) >= 0:
            length = int(re.search(rb"Content-Length: (\d+)", self.buffer[:end])[1])
            if len(self.buffer) < end + 4 + length:
                return
            self.messages.append(json.loads(self.buffer[end + 4:end + 4 + length]))
            self.buffer = self.buffer[end + 4 + length:]

    def wait(self, predicate, what="a message"):
        deadline, seen = time.monotonic() + 60 * SCALE, 0
        while True:
            for message in self.messages[seen:]:
                if predicate(message):
                    return message
            seen = len(self.messages)
            assert time.monotonic() < deadline, f"no {what}\n" + self.text()[-4000:]
            self.pump()

    def text(self):
        return self.log.read_text()

    def wait_log(self, pattern, count=1):
        deadline = time.monotonic() + 60 * SCALE
        while len(found := re.findall(pattern, self.text(), re.M)) < count:
            assert time.monotonic() < deadline, f"no {pattern}\n" + self.text()[-4000:]
            self.pump()
        return found

    def write(self, path, text):
        """Opens the document, or replaces it with its next version."""
        version = self.versions[path] = self.versions.get(path, 0) + 1
        document = {"uri": path.as_uri(), "version": version}
        if version == 1:
            self.send(method="textDocument/didOpen",
                      params={"textDocument": {**document, "languageId": "gti", "text": text}})
        else:
            self.send(method="textDocument/didChange",
                      params={"textDocument": document, "contentChanges": [{"text": text}]})
        return version

    def published(self, path):
        return [(m["params"].get("version"), [d["message"] for d in m["params"]["diagnostics"]])
                for m in self.messages if m.get("method") == "textDocument/publishDiagnostics"
                and m["params"]["uri"] == path.as_uri()]

    def diagnostics(self, path, version):
        self.wait(lambda m: m.get("method") == "textDocument/publishDiagnostics"
                  and m["params"]["uri"] == path.as_uri() and m["params"].get("version") == version,
                  f"diagnostics of version {version}")
        return [found for published, found in self.published(path) if published == version][-1]

    def workers(self):
        return [int(pid) for pid in re.findall(r"^macro-resident worker .*event=start .* pid=(\d+)", self.text(), re.M)]

    def stop(self):
        self.send(id=9999, method="shutdown")
        self.wait(lambda m: m.get("id") == 9999, "shutdown reply")
        self.send(method="exit")
        assert self.process.wait(30 * SCALE) == 0, self.text()[-4000:]
        self.gone(0)
        assert not list(self.temporary.glob("gti-macro-*")), list(self.temporary.iterdir())

    def gone(self, seconds):
        """No worker this server started is left after `seconds`."""
        started, deadline = self.workers(), time.monotonic() + seconds * SCALE
        while left := [pid for pid in started if alive(pid)]:
            assert time.monotonic() < deadline, f"workers left: {left}\n" + self.text()[-4000:]
            time.sleep(0.02)
        return started


def records(namespace):
    return {file for kind in ("producers", "libraries", "expansions")
            for file in (HOME / f".gti-macro-{kind}-v1" / namespace).glob("[0-9a-f]*")}


def program(root, name, gap="", start=0):
    directory = root / name
    directory.mkdir()
    library = directory / "library.gti"
    library.write_text(LIBRARY % (gap, start))
    return directory / "main.gti", library


def default_engine(root, namespace):
    main, _ = program(root, "default")
    main.write_text(MACRO % (1, ""))
    for engine, used in ((None, "aot"), ("interpreter", "interpreter")):
        server = Server(root, namespace, engine)
        assert server.diagnostics(main, server.write(main, MACRO % (1, ""))) == []
        engines = set(server.wait_log(r"^macro-request .* engine=(\w+)"))
        assert engines == {used}, (engine, engines)
        assert bool(server.workers()) == (used == "aot"), server.text()
        server.stop()
    assert records(namespace), "the server saved nothing"
    # The options every host refuses, by name.
    plain = {k: v for k, v in os.environ.items() if k != "GTI_MACRO_ENGINE"}
    for name, value in (("GTI_MACRO_ENGINE", "jit"), ("GTI_NATIVE_MACROS", "force"), ("GTI_MACRO_CACHE_BYTES", "12x")):
        done = subprocess.run([LSP, "--version"], env=dict(plain, **{name: value}), capture_output=True, text=True)
        assert done.returncode == 1 and name in done.stderr, done


def refusal(root, namespace):
    main, library = program(root, "refusal", GAP)
    server = Server(root, namespace)
    found = server.diagnostics(main, server.write(main, MACRO % (1, "")))
    assert any("The native macro engine does not support procedural macro 'choose'" in text
               and "GTI_MACRO_ENGINE=interpreter" in text for text in found), found
    # The macro's own unsaved edit removes the gap; the server is still there.
    server.write(library, LIBRARY % ("", 0))
    assert server.diagnostics(main, server.write(main, MACRO % (2, ""))) == []
    server.stop()


def lost_worker(root, namespace):
    main, _ = program(root, "lost")
    # Between requests: the next one finds it gone and starts another.
    server = Server(root, namespace, GTI_MACRO_DISABLE_REPLAY="1")
    assert server.diagnostics(main, server.write(main, MACRO % (1, ""))) == []
    os.kill(server.workers()[-1], signal.SIGKILL)
    assert server.diagnostics(main, server.write(main, MACRO % (2, ""))) == []
    assert len(server.workers()) == 2, server.text()
    server.stop()
    # In a request, and again in its one retry: a diagnostic, for that version
    # only. An edit elsewhere in the document runs the macro again.
    server = Server(root, namespace, GTI_MACRO_DISABLE_REPLAY="1", GTI_COMPILER_VALIDATION="1",
                    GTI_TEST_PROCEDURAL_QUERY_DELAY_MS="0")
    os.chmod(server.temporary, 0o500)
    if os.geteuid():
        found = server.diagnostics(main, server.write(main, MACRO % (3, "")))
        assert any("The native macro engine could not run procedural macro 'choose'" in text
                   for text in found), found
        os.chmod(server.temporary, 0o700)
        assert server.diagnostics(main, server.write(main, MACRO % (3, " + 1"))) == []
    os.chmod(server.temporary, 0o700)
    server.stop()


def replaced_versions(root, namespace):
    """Every publication belongs to its own version, and versions only grow."""
    main, library = program(root, "replaced")
    server = Server(root, namespace, GTI_MACRO_DISABLE_REPLAY="1", GTI_COMPILER_VALIDATION="1",
                    GTI_TEST_PROCEDURAL_COMPILE_DELAY_MS="150")
    server.write(library, LIBRARY % ("", 100))
    before, wrong = records(namespace), {}
    for step in range(12):
        # Odd versions have an error whose text names the version.
        name = f"missing{step}"
        server.write(library, LIBRARY % ("", 101 + step))
        version = server.write(main, MACRO % (step, f" + {name}" if step % 2 else ""))
        wrong[version] = name if step % 2 else None
        # Interrupt at a different point each time.
        until = time.monotonic() + 0.03 * step
        while time.monotonic() < until:
            server.pump(0.01)
    last = max(wrong)
    server.diagnostics(main, last)
    until = time.monotonic() + 1.5
    while time.monotonic() < until:
        server.pump()
    seen = [entry for entry in server.published(main) if entry[0] is not None]
    assert [version for version, _ in seen] == sorted(version for version, _ in seen), seen
    for version, found in seen:
        names = set(re.findall(r"missing\d+", " ".join(found)))
        assert names == ({wrong[version]} if wrong[version] else set()), (version, found)
    # A cancelled request ends before it publishes a library.
    log = server.text()
    done = re.findall(r"^macro-library request=\d+ .* published=(\d)", log, re.M)
    assert len(done) < len(re.findall(r"^macro-request ", log, re.M)), "no request was interrupted"
    server.stop()
    # No version was on disk.
    assert set(done) <= {"0"} and records(namespace) == before, done


def saving(root, namespace):
    """Records are written only while every open document is its file's text."""
    main, library = program(root, "saving", start=200)
    other, second = main.with_name("other.gti"), main.with_name("second.gti")
    main.write_text(MACRO % (1, ""))
    second.write_text(MACRO % (5, ""))
    other.write_text("int main() { return 0; }\n")
    before = records(namespace)
    # An unsaved document that has nothing to do with the macro.
    server = Server(root, namespace)
    assert server.diagnostics(other, server.write(other, "int main() { return 1; }\n")) == []
    assert server.diagnostics(main, server.write(main, main.read_text())) == []
    assert "aot" in server.wait_log(r"^macro-execution engine=(\w+)"), server.text()
    # The macro's own unsaved text: used, and not saved.
    server.write(library, LIBRARY % (GAP, 200))
    found = server.diagnostics(main, server.write(main, MACRO % (2, "")))
    assert any("does not support procedural macro" in text for text in found), found
    server.write(library, LIBRARY % ("", 201))
    assert server.diagnostics(main, server.write(main, MACRO % (3, ""))) == []
    assert records(namespace) == before, records(namespace) - before
    # Saving starts no analysis, so by itself it saves no macro.
    requests = len(re.findall("^macro-request ", server.text(), re.M))
    for path, text in ((other, "int main() { return 1; }\n"), (library, LIBRARY % ("", 201)), (main, MACRO % (3, ""))):
        path.write_text(text)
        server.send(method="textDocument/didSave", params={"textDocument": {"uri": path.as_uri()}})
    until = time.monotonic() + 1
    while time.monotonic() < until:
        server.pump()
    assert len(re.findall("^macro-request ", server.text(), re.M)) == requests
    assert records(namespace) == before
    # The next analysis that runs the library saves it, with every file saved.
    assert server.diagnostics(second, server.write(second, second.read_text())) == []
    server.stop()
    assert any("libraries" in str(file) for file in records(namespace) - before)
    # Clean from the start: proof, library and expansion.
    library.write_text(LIBRARY % ("", 202))
    before = records(namespace)
    server = Server(root, namespace)
    for path in (library, main):
        assert server.diagnostics(path, server.write(path, path.read_text())) == []
    server.stop()
    kinds = {file.parent.parent.name for file in records(namespace) - before}
    assert len(kinds) == (2 if ENFORCING else 3), kinds
    assert (".gti-macro-producers-v1" in kinds) != ENFORCING, kinds


def producers(root, namespace):
    """Unsaved buffers share verified code, never a previous invocation."""
    main, library = program(root, "producers")
    before = records(namespace)
    server = Server(root, namespace, GTI_MACRO_DISABLE_REPLAY="1")

    def prepare_count():
        return len(re.findall(r"^macro-proof .* staged=1 ", server.text(), re.M))

    def prepared(count):
        """Once for each version of the macro, or again for each request."""
        requests = len(re.findall("^macro-request ", server.text(), re.M))
        return prepare_count() == (requests if ENFORCING else count)

    try:
        for value in (1, 2, 3):
            previous = len(server.text())
            assert server.diagnostics(main, server.write(main, MACRO % (value, ""))) == []
            log = server.text()[previous:]
            assert re.search(r"^macro-request .* name=choose ", log, re.M), log[-1800:]
            if value > 1:
                assert bool(re.search(r"^macro-proof .* state=hit staged=0 ", log, re.M)) != ENFORCING, log[-1800:]
            assert prepared(1), log[-1800:]
        # An overlay changes a helper. Its restored caller must now fail at
        # the new invocation, including after a second edit of that caller.
        server.write(library, LIBRARY % ("", -10))
        for value in (4, 5):
            messages = server.diagnostics(main, server.write(main, MACRO % (value, "")))
            assert any("wrong" in text for text in messages), messages
            assert prepared(2), server.text()[-1800:]
    finally:
        server.stop()
    assert records(namespace) == before, records(namespace) - before


def ends(root, namespace):
    """Exit, kill and exit in the middle of a compilation leave no worker."""
    main, library = program(root, "ends")
    for how in ("kill", "terminate"):
        server = Server(root, namespace, GTI_MACRO_DISABLE_REPLAY="1")
        server.diagnostics(main, server.write(main, MACRO % (1, "")))
        assert server.workers() and all(map(alive, server.workers()))
        getattr(server.process, how)()
        server.process.wait(30 * SCALE)
        assert server.gone(3), how
    server = Server(root, namespace, GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_DISABLE_CACHE="1",
                    GTI_COMPILER_VALIDATION="1", GTI_TEST_PROCEDURAL_COMPILE_DELAY_MS="500")
    server.diagnostics(main, server.write(main, MACRO % (1, "")))
    server.write(library, LIBRARY % ("", 7))
    server.write(main, MACRO % (2, ""))
    server.wait_log("^macro-request ", 2)
    server.stop()


def main():
    namespace = secrets.token_hex(32)
    try:
        with tempfile.TemporaryDirectory(prefix="gti-native-lsp-") as directory:
            root = Path(directory).resolve()
            for case in (default_engine, refusal, lost_worker, replaced_versions, saving, producers, ends):
                case(root, namespace)
                print(f"{case.__name__} passed", flush=True)
    finally:
        for kind in ("producers", "libraries", "expansions"):
            shutil.rmtree(HOME / f".gti-macro-{kind}-v1" / namespace, ignore_errors=True)


main()
