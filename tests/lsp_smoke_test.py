#!/usr/bin/env python3

"""Protocol smoke test for the GTI language server."""

import json
import os
import pathlib
import select
import shutil
import subprocess
import sys
import tempfile
import time


def frame(message):
    payload = json.dumps(message, separators=(",", ":")).encode("utf-8")
    return b"Content-Length: " + str(len(payload)).encode() + b"\r\n\r\n" + payload


def decode_messages(output):
    messages = []
    offset = 0
    while offset < len(output):
        header_end = output.find(b"\r\n\r\n", offset)
        if header_end < 0:
            raise AssertionError("LSP response has an incomplete header")
        headers = output[offset:header_end].decode("ascii").split("\r\n")
        content_length = None
        for header in headers:
            name, value = header.split(":", 1)
            if name.lower() == "content-length":
                content_length = int(value.strip())
        if content_length is None:
            raise AssertionError("LSP response is missing Content-Length")
        payload_start = header_end + 4
        payload_end = payload_start + content_length
        messages.append(json.loads(output[payload_start:payload_end]))
        offset = payload_end
    return messages


def lsp_position(source, offset):
    prefix = source[:offset]
    line = prefix.count("\n")
    line_text = prefix.rsplit("\n", 1)[-1]
    character = len(line_text.encode("utf-16-le")) // 2
    return {"line": line, "character": character}






def has_error_diagnostics(params):
    return any(
        diagnostic.get("severity", 1) == 1
        for diagnostic in params.get("diagnostics", [])
    )


def semantic_tokens_by_position(data):
    tokens = {}
    line = 0
    character = 0
    for index in range(0, len(data), 5):
        delta_line, delta_start, length, token_type, modifiers = data[
            index : index + 5
        ]
        if delta_line:
            line += delta_line
            character = delta_start
        else:
            character += delta_start
        tokens[(line, character)] = {
            "length": length,
            "type": token_type,
            "modifiers": modifiers,
        }
    return tokens


def discover_standard_library_root(executable):
    configured = os.environ.get("GTI_STDLIB_PATH")
    if configured:
        configured_path = pathlib.Path(configured).resolve()
        return (
            configured_path.parent
            if configured_path.suffix == ".gti"
            else configured_path
        )

    resolved_executable = shutil.which(executable)
    if resolved_executable:
        installed_root = (
            pathlib.Path(resolved_executable).resolve().parent.parent
            / "share"
            / "gti"
            / "stdlib"
        )
        if (installed_root / "prelude.gti").is_file():
            return installed_root

    return pathlib.Path(__file__).resolve().parent.parent / "stdlib"


class LspSession:
    def __init__(self, executable, arguments=None, environment=None):
        self.process = subprocess.Popen(
            [executable, *(arguments or [])],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=environment,
        )
        self.buffer = b""

    def send(self, message):
        self.process.stdin.write(frame(message))
        self.process.stdin.flush()

    # A deadline, not a delay: an awaited message normally arrives at once.
    # A cold aggregate `import std;` analyses the whole standard library
    # before its first publication, which takes about 10 s on a Linux CI
    # host, so the default leaves room for that. Tests asserting that no
    # message arrives pass their own short timeout.
    def receive_until(self, predicate, timeout=60):
        deadline = time.monotonic() + timeout
        received = []
        while time.monotonic() < deadline:
            header_end = self.buffer.find(b"\r\n\r\n")
            if header_end >= 0:
                headers = self.buffer[:header_end].decode("ascii").split("\r\n")
                content_length = next(
                    int(value.strip())
                    for name, value in (header.split(":", 1) for header in headers)
                    if name.lower() == "content-length"
                )
                payload_start = header_end + 4
                payload_end = payload_start + content_length
                if len(self.buffer) >= payload_end:
                    message = json.loads(self.buffer[payload_start:payload_end])
                    self.buffer = self.buffer[payload_end:]
                    received.append(message)
                    if predicate(message):
                        return message
                    continue

            remaining = deadline - time.monotonic()
            ready, _, _ = select.select(
                [self.process.stdout.fileno()], [], [], max(remaining, 0)
            )
            if not ready:
                break
            chunk = os.read(self.process.stdout.fileno(), 65536)
            if not chunk:
                break
            self.buffer += chunk

        stderr = ""
        ready, _, _ = select.select([self.process.stderr.fileno()], [], [], 0)
        if ready:
            stderr = os.read(self.process.stderr.fileno(), 65536).decode(
                errors="replace"
            )
        raise AssertionError(
            f"timed out waiting for LSP message; received {received}; stderr: {stderr}"
        )

    def close(self):
        self.send({"jsonrpc": "2.0", "id": 99, "method": "shutdown", "params": None})
        self.receive_until(lambda message: message.get("id") == 99)
        self.send({"jsonrpc": "2.0", "method": "exit", "params": None})
        self.process.wait(timeout=5)
        if self.process.returncode != 0:
            raise AssertionError(
                f"gti_lsp exited with {self.process.returncode}: "
                f"{self.process.stderr.read().decode(errors='replace')}"
            )


def test_inheritance_tooling(executable, root):
    source = (
        "interface Renderable{int render(int frame);};\n"
        "class Base{public:virtual int tick(int frame){return frame;} public: Base() = default; };\n"
        "class Sprite:public Base,public Renderable{public:"
        "int tick(int frame)override{return frame;}"
        "int render(int frame)override{return this.tick(frame);} public: Sprite() = default; };\n"
        "int invoke(Renderable& value){return value.render(1);}\n"
        "interface RangeIteratorContract<T>{T& operator*();"
        "void operator++()mut;};\n"
        "class RangeIterator:public RangeIteratorContract<int>{"
        "mut int current=0;public:int& operator*()override{return this.current;}"
        "void operator++()mut override{this.current++;}"
        "bool operator!=(RangeIterator& other){"
        "return this.current!=other.current;} public: RangeIterator() = default; };\n"
        "class Range{public:RangeIterator begin(){return RangeIterator();}"
        "RangeIterator end(){return RangeIterator();} public: Range() = default; };\n"
        "int sum(Range& values){mut int result=0;"
        "for(auto& value:values){result+=value;}return result;}\n"
        "struct Meter{int value;implicit Meter(int initial):value(initial){}};\n"
        "int echo(int implicit){return implicit;}\n"
        "struct Gauge{int raw;implicit operator Meter(){return Meter(this.raw);}};\n"
    )
    path = root / "inheritance-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        data = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(data)

        def token_type(text, start=0):
            position = lsp_position(source, source.index(text, start))
            return tokens[(position["line"], position["character"])]["type"]

        assert token_type("interface") == 0
        assert token_type("Renderable") == 4
        sprite_base = source.index("Base", source.index("class Sprite"))
        assert token_type("Base", sprite_base) == 4
        assert token_type("virtual") == 0
        assert token_type("override") == 0
        # `implicit` is a keyword only as a constructor or conversion operator
        # modifier.
        assert token_type("implicit") == 0
        assert token_type("implicit", source.index("int implicit")) != 0
        conversion = source.index("implicit operator Meter")
        assert token_type("implicit", conversion) == 0
        # A conversion operator is named by its target in hover and outline.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 10,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(
                        source, conversion + len("implicit ") + 1
                    ),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 10)[
            "result"
        ]
        assert "implicit Gauge::operator Meter()" in hover["contents"]["value"], hover
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 11,
                "method": "textDocument/documentSymbol",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        outline = session.receive_until(lambda message: message.get("id") == 11)[
            "result"
        ]
        assert any(symbol["name"] == "operator Meter" for symbol in outline), outline
        render_call = source.index("render", source.index("return value.render"))
        assert token_type("render", render_call) == 6
        range_binding = source.index("value", source.index("for(auto& value"))
        assert token_type("value", range_binding) == 7
        range_colon = source.index(":", source.index("for(auto& value"))
        colon_position = lsp_position(source, range_colon)
        assert tokens[(colon_position["line"], colon_position["character"])][
            "type"
        ] == 12

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        formatted = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ][0]["newText"]
        assert "interface Renderable {" in formatted
        assert "class Sprite : public Base, public Renderable {" in formatted
        assert "int render(int frame) override {" in formatted
        assert "void operator++() mut override {" in formatted
        assert "for (auto& value : values) {" in formatted

        invalid_source = (
            "interface Invalid { int state = 0; "
            "int legacy() = 0; };\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and bool(message["params"]["diagnostics"])
        )["params"]["diagnostics"]
        assert any(item.get("code") == "GTI-S2041" for item in diagnostics)
        assert any(
            "implicitly pure" in item.get("message", "") for item in diagnostics
        )
    finally:
        session.close()


def test_interface_static_methods_tooling(executable, root):
    source = (
        "interface Window {\n"
        "  static int Create(int backend) {\n"
        "    return backend == 0 ? default_width() : 320;\n"
        "  }\n"
        "  int width();\n"
        "private:\n"
        "  static int default_width() { return 800; }\n"
        "};\n"
        "class DesktopWindow : public Window {\n"
        "public:\n"
        "  int width() override { return Window::Create(0); }\n"
        " public: DesktopWindow() = default; };\n"
        "int observe(Window& window) { return window.width(); }\n"
        "int main() { DesktopWindow window{};\n"
        "  return observe(window) == Window::Create(0) ? 0 : 1; }\n"
    )
    path = root / "interface-static-methods.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send({
            "jsonrpc": "2.0", "id": 1, "method": "initialize",
            "params": {"capabilities": {"textDocument": {
                "hover": {"contentFormat": ["markdown"]},
                "completion": {"completionItem": {"snippetSupport": True}},
            }}},
        })
        initialized = session.receive_until(lambda message: message.get("id") == 1)[
            "result"
        ]
        legend = initialized["capabilities"]["semanticTokensProvider"]["legend"]
        static_modifier = 1 << legend["tokenModifiers"].index("static")
        method_type = legend["tokenTypes"].index("method")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)

        def request(request_id, method, offset, text=source):
            session.send({
                "jsonrpc": "2.0", "id": request_id, "method": method,
                "params": {"textDocument": {"uri": uri},
                           "position": lsp_position(text, offset)},
            })
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        declaration = source.index("Create(int backend)")
        call = source.rindex("Create(0)")
        expected_signature = "static int32_t Window::Create(int32_t backend)"
        for request_id, offset in ((2, declaration + 1), (3, call + 1)):
            hover = request(request_id, "textDocument/hover", offset)
            assert hover["contents"]["value"].startswith(
                f"```gti\n{expected_signature}\n```"
            ), hover
        definition = request(4, "textDocument/definition", call + 1)
        assert definition == {
            "uri": uri,
            "range": {"start": lsp_position(source, declaration),
                      "end": lsp_position(source, declaration + len("Create"))},
        }, definition

        qualified = request(9, "textDocument/completion", call)
        qualified_labels = {item["label"] for item in qualified["items"]}
        assert "Create" in qualified_labels, qualified
        assert "default_width" not in qualified_labels, qualified

        session.send({
            "jsonrpc": "2.0", "id": 5,
            "method": "textDocument/semanticTokens/full",
            "params": {"textDocument": {"uri": uri}},
        })
        data = session.receive_until(lambda message: message.get("id") == 5)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(data)
        for offset in (declaration, call):
            position = lsp_position(source, offset)
            token = tokens[(position["line"], position["character"])]
            assert token["type"] == method_type, token
            assert token["modifiers"] & static_modifier, token

        session.send({
            "jsonrpc": "2.0", "id": 6, "method": "textDocument/formatting",
            "params": {"textDocument": {"uri": uri},
                       "options": {"tabSize": 2, "insertSpaces": True}},
        })
        formatted = session.receive_until(lambda message: message.get("id") == 6)[
            "result"
        ][0]["newText"]
        assert "interface Window {" in formatted, formatted
        assert "static int Create(int backend) {" in formatted, formatted

        def change(text, version):
            session.send({
                "jsonrpc": "2.0", "method": "textDocument/didChange",
                "params": {"textDocument": {"uri": uri, "version": version},
                           "contentChanges": [{"text": text}]},
            })
            return session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == version
            )["params"]

        completion_source = source.replace(
            "observe(window) == Window::Create(0)",
            "observe(window) == Window::Cre",
        )
        change(completion_source, 2)
        prefix = completion_source.rindex("Window::Cre") + len("Window::Cre")
        completion = request(
            7, "textDocument/completion", prefix, completion_source
        )
        create = next(
            item for item in completion["items"] if item["label"] == "Create"
        )
        assert create["kind"] == 2, create
        assert create["detail"] == expected_signature, create

        # A declaration without a body is not an abstract static requirement.
        unused_declaration = (
            "interface Declared { static int Missing(); int read(); };\n"
            "class Reader : public Declared { public: "
            "int read() override { return 1; }  public: Reader() = default; };\n"
            "int main() { Reader reader{}; return reader.read() - 1; }\n"
        )
        assert not has_error_diagnostics(change(unused_declaration, 3))
        cases = (
            ("interface Broken { int read() { return 1; } };\n"
             "int main() { return 0; }\n", "GTI-S2041", "cannot have a body"),
            ("interface Broken { static int Helper() = 0; };\n"
             "int main() { return 0; }\n", "GTI-S2042", "cannot be virtual"),
            ("interface Broken { virtual static int Helper() { return 1; } };\n"
             "int main() { return 0; }\n", "GTI-S2042", "cannot be virtual"),
            ("interface Broken { static int Helper() override { return 1; } };\n"
             "int main() { return 0; }\n", "GTI-S2042", "cannot be virtual"),
        )
        for version, (text, code, wording) in enumerate(cases, start=4):
            publication = change(text, version)
            assert any(
                item.get("code") == code and wording in item.get("message", "")
                for item in publication["diagnostics"]
            ), publication

        # Editor declaration snapshots permit ordinary bodyless source calls;
        # closed artifact requests diagnose missing definitions with GTI-S2106.
        selected_declaration = (
            "interface Declared { static int Missing(); };\n"
            "int main() { return Declared::Missing(); }\n"
        )
        assert not has_error_diagnostics(change(selected_declaration, 4 + len(cases)))

        # Recovery must restore the concrete method and clear old diagnostics.
        restored = change(source, 5 + len(cases))
        assert not has_error_diagnostics(restored), restored
        assert request(8, "textDocument/definition", call + 1) == definition
    finally:
        session.close()


def test_parser_depth_and_formatter_token_boundaries(executable, root):
    deep_source = (
        "int32_t nested() { return "
        + "(" * 600
        + "0"
        + ")" * 600
        + "; }\n"
    )
    path = root / "parser-depth-and-formatting.gti"
    path.write_text(deep_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": deep_source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and any(
                diagnostic.get("code") == "GTI-P0005"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item for item in publication["diagnostics"] if item["code"] == "GTI-P0005"
        )
        assert diagnostic["data"] == {
            "phase": "parsing",
            "hints": [
                "Split the expression, type, or statement into shallower parts."
            ],
        }, diagnostic
        assert "fixes" not in diagnostic["data"], diagnostic

        # Completion performs its own frontend analysis on a separate worker.
        # It must receive the same bounded source without exhausting the
        # platform's secondary-thread stack or terminating the server.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 20,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(deep_source, deep_source.index("0")),
                },
            }
        )
        deep_completion = session.receive_until(
            lambda message: message.get("id") == 20
        )["result"]
        assert isinstance(deep_completion["items"], list), deep_completion

        boundary_source = "& &m"
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": boundary_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        formatted = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ][0]["newText"]
        assert formatted == "& &m\n", formatted

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": formatted}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        reformatted = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert reformatted == [], reformatted
    finally:
        session.close()


def test_unsaved_dependency_reanalysis(executable, root):
    library_path = root / "overlay-library.gti"
    root_path = root / "overlay-root.gti"
    disk_source = (
                      'export module overlay_library;\n'
                      'export int overlay_value = "stale disk text";\n'
                  )
    valid_source = disk_source.replace('"stale disk text"', "1")
    invalid_buffer_source = disk_source.replace("stale disk text", "unsaved buffer text")
    root_source = (
        'import "overlay-library.gti";\n'
        "int main() { return overlay_value; }\n"
    )
    library_path.write_text(disk_source, encoding="utf-8")
    root_path.write_text(root_source, encoding="utf-8")
    library_uri = library_path.resolve().as_uri()
    root_uri = root_path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": root_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": root_source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == library_uri
            and bool(message["params"]["diagnostics"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": library_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": disk_source,
                    }
                },
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": library_uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == library_uri
            and message["params"].get("version") == 2
            and not has_error_diagnostics(message["params"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": library_uri, "version": 3},
                    "contentChanges": [{"text": invalid_buffer_source}],
                },
            }
        )
        unsaved_diagnostic = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == library_uri
            and message["params"].get("version") == 3
            and bool(message["params"]["diagnostics"])
        )
        assert any(
            diagnostic["code"] == "GTI-S2003"
            for diagnostic in unsaved_diagnostic["params"]["diagnostics"]
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": library_uri, "version": 4},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == library_uri
            and message["params"].get("version") == 4
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_dependency_chain_reanalysis_count(executable, root):
    # Each file imports the one before it, so every later file depends on
    # every earlier one. Re-analysing an unchanged dependant must not make the
    # dependants above it discard their results and analyse again.
    paths = [root / f"chain-{index}.gti" for index in range(5)]
    sources = ["export module chain_0;\nexport int chain_0() { return 0; }\n"]
    for index in range(1, len(paths)):
        sources.append(
            f"export module chain_{index};\n"
            f'import "chain-{index - 1}.gti";\n'
            f"export int chain_{index}() {{ return chain_{index - 1}() + 1; }}\n"
        )
    for path, source in zip(paths, sources):
        path.write_text(source, encoding="utf-8")
    uris = [path.resolve().as_uri() for path in paths]
    trace_path = root / "chain-trace.jsonl"
    trace_path.unlink(missing_ok=True)

    def analysis_records():
        if not trace_path.exists():
            return []
        return [
            record
            for record in (
                json.loads(line)
                for line in trace_path.read_text(encoding="utf-8").splitlines(keepends=True)
                if line.endswith("\n")
            )
            if record["kind"] == "analysis"
        ]

    def analyses():
        return [pathlib.Path(record["uri"]).name for record in analysis_records()]

    # One worker makes the request-first ordering below observable; the pool
    # test covers concurrent workers.
    session = LspSession(
        executable,
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_ANALYSIS_WORKERS="1",
        ),
    )
    closed = False
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        # Opening from the base upward never invalidates an open dependant.
        for uri, source in zip(uris, sources):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": uri,
                            "languageId": "gti",
                            "version": 1,
                            "text": source,
                        }
                    },
                }
            )
            opened = session.receive_until(
                lambda message, uri=uri: message.get("method")
                == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
            )
            assert not has_error_diagnostics(opened["params"])
        assert len(analyses()) == len(paths), analyses()

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uris[0], "version": 2},
                    "contentChanges": [{"text": sources[0] + "// edited\n"}],
                },
            }
        )
        # A request waiting on the top document runs its analysis before the
        # dependants queued ahead of it.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uris[-1]},
                    "position": lsp_position(sources[-1], sources[-1].index("int chain_") + len("int ")),
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 2)
        # Observe completion of the background dependency wave before shutting
        # down; shutdown cancels any work that has not finished yet.
        deadline = time.monotonic() + 60
        while len(analyses()) < 2 * len(paths) and time.monotonic() < deadline:
            time.sleep(0.01)
        reanalyzed = analyses()[len(paths):]
        assert sorted(reanalyzed) == sorted(path.name for path in paths), reanalyzed
        assert reanalyzed.index(paths[-1].name) <= 1, reanalyzed
        # The edit made every snapshot stale, so none keeps its whole-program
        # result while the single worker re-analyses them one at a time; each
        # finished analysis sees only the results already republished.
        retained = [
            record["retainedFrontends"]
            for record in analysis_records()[len(paths):]
        ]
        assert retained == [min(index, 2) for index in range(len(paths))], retained
        # The first root analysed in the wave has since been evicted.
        # Its symbols must still be available without another editor change.
        cold = next(index for index, path in enumerate(paths) if path.name == reanalyzed[0])
        session.send({
            "jsonrpc": "2.0", "id": 3, "method": "textDocument/documentSymbol",
            "params": {"textDocument": {"uri": uris[cold]}},
        })
        response = session.receive_until(lambda message: message.get("id") == 3)
        assert any(symbol["name"] == f"chain_{cold}" for symbol in response["result"]), response
        assert analyses()[-1] == paths[cold].name
        session.close()
        closed = True
    finally:
        if not closed:
            session.close()


# Generated documents that keep one whole-program analysis busy for longer
# than an edit burst (well over a second on a development machine). Analysis
# memory grows quadratically with the number of initialized globals: 8000
# peaked above 9 GiB in one gti_lsp, which exhausted 16 GiB hosted runners
# (GitHub reported them lost) in full validation; 4000 peak near 3 GiB.
SLOW_DOCUMENT_GLOBALS = 4000


def test_analysis_pool_runs_one_analysis_per_document(executable, root):
    # With several pool workers, a burst of edits to one document must not
    # start a second analysis of it while the first is still running. The
    # newest edit waits and replaces every intermediate one.
    path = root / "pool-burst.gti"
    # Large enough that each analysis is still running while the later edits
    # arrive, so free workers would otherwise pick them up.
    source = "".join(
        f"int pool_{index} = {index};\n"
        for index in range(SLOW_DOCUMENT_GLOBALS)
    )
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    trace_path = root / "pool-trace.jsonl"
    trace_path.unlink(missing_ok=True)
    session = LspSession(
        executable,
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_ANALYSIS_WORKERS="4",
        ),
    )
    closed = False
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)
        last_version = 11
        for version in range(2, last_version + 1):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didChange",
                    "params": {
                        "textDocument": {"uri": uri, "version": version},
                        "contentChanges": [
                            {"text": source + f"// edit {version}\n"}
                        ],
                    },
                }
            )
            time.sleep(0.05)
        final = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == last_version,
            timeout=60,
        )
        assert not has_error_diagnostics(final["params"])
        session.close()
        closed = True
        records = [
            json.loads(line)
            for line in trace_path.read_text(encoding="utf-8").splitlines()
        ]
        intervals = sorted(
            (
                record["finishedMicroseconds"] - record["elapsedMicroseconds"],
                record["finishedMicroseconds"],
                record["generation"],
            )
            for record in records
            if record["kind"] in ("analysis", "cancelled")
        )
        assert len(intervals) >= 2, intervals
        for earlier, later in zip(intervals, intervals[1:]):
            assert earlier[1] <= later[0], intervals
    finally:
        if not closed:
            session.close()


def test_newer_edit_cancels_running_analysis(executable, root):
    # An edit that arrives while its document is being analysed stops that
    # analysis at a safe point: only the newer text is published, and the
    # stopped run is traced as cancelled rather than completed.
    path = root / "cancel-burst.gti"
    source = "".join(
        f"int cancel_{index} = {index};\n"
        for index in range(SLOW_DOCUMENT_GLOBALS)
    )
    # The intermediate erroneous snapshot skips later lowering and can finish
    # much faster than the valid snapshots. Give its frontend enough work for
    # the next edit to reach cancellation, rather than timing valid lowering.
    intermediate_source = source + "".join(
        f"int intermediate_{index} = {index};\n" for index in range(32000)
    )
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    trace_path = root / "cancel-trace.jsonl"
    trace_path.unlink(missing_ok=True)
    session = LspSession(
        executable,
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_UPDATE_DEBOUNCE_MS="0",
        ),
    )
    closed = False
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)
        for version, text in (
            (2, intermediate_source + "int cancel_error = cancel_missing;\n"),
            (3, source),
        ):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didChange",
                    "params": {
                        "textDocument": {"uri": uri, "version": version},
                        "contentChanges": [{"text": text}],
                    },
                }
            )
            time.sleep(0.05)
        published = []

        def until_final(message):
            if (
                message.get("method") != "textDocument/publishDiagnostics"
                or message["params"]["uri"] != uri
            ):
                return False
            published.append(message["params"].get("version"))
            return message["params"].get("version") == 3

        final = session.receive_until(until_final, timeout=60)
        assert not has_error_diagnostics(final["params"]), final
        assert 2 not in published, published
        session.close()
        closed = True
        records = [
            json.loads(line)
            for line in trace_path.read_text(encoding="utf-8").splitlines()
        ]
        kinds = {
            record["generation"]: record["kind"]
            for record in records
            if record["kind"] in ("analysis", "cancelled")
        }
        assert kinds.get(2) == "cancelled", records
        assert kinds.get(3) == "analysis", records
    finally:
        if not closed:
            session.close()


def test_preamble_concept_proofs_across_snapshots(executable, root):
    # A concept proved of standard-library types, and a concrete effect query
    # over standard-library instances, in one snapshot are reused by the next
    # snapshot that adopts the same preamble; the reuse does not change what
    # the edit reports.
    path = root / "concept-proofs.gti"
    source = (
        "import std.string;\nimport std.vector;\n"
        "int count(std::vector<std::string>& names) {\n"
        "  return int(names.size());\n}\n"
        "int seed() {\n  mut std::vector<std::string> names{};\n"
        "  names.push_back(std::string(\"b\"));\n  return count(names);\n}\n"
        "int seeded = seed();\n"
        "int main() {\n  mut std::vector<std::string> names{};\n"
        "  names.push_back(std::string(\"a\"));\n"
        "  return count(names) - seeded;\n}\n"
    )
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    trace_path = root / "concept-proofs.jsonl"
    trace_path.unlink(missing_ok=True)
    session = LspSession(
        executable,
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_UPDATE_DEBOUNCE_MS="0",
            GTI_LSP_ANALYSIS_WORKERS="1",
        ),
    )
    closed = False
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)
        # The first snapshot defers the preamble build; the edits below run
        # once the preamble worker has stored it, so they all adopt it.
        deadline = time.monotonic() + 120
        while not (
            trace_path.exists()
            and any(
                json.loads(line)["kind"] == "preamble"
                for line in trace_path.read_text(encoding="utf-8").splitlines()
            )
        ):
            assert time.monotonic() < deadline, "preamble never built"
            time.sleep(0.05)
        for version, text, broken in (
            (2, source + "int broken = missing_name;\n", True),
            (3, source, False),
        ):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didChange",
                    "params": {
                        "textDocument": {"uri": uri, "version": version},
                        "contentChanges": [{"text": text}],
                    },
                }
            )
            published = session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == version,
                timeout=60,
            )
            assert has_error_diagnostics(published["params"]) == broken, published
            # This test measures reuse by completed semantic snapshots. An
            # editor can receive its repair before that snapshot is ready.
            session.send({
                "jsonrpc": "2.0", "id": version,
                "method": "textDocument/documentSymbol",
                "params": {"textDocument": {"uri": uri}},
            })
            reply = session.receive_until(lambda message: message.get("id") == version)
            assert "result" in reply, reply
        session.close()
        closed = True
        records = [
            json.loads(line)
            for line in trace_path.read_text(encoding="utf-8").splitlines()
            if json.loads(line)["kind"] == "analysis"
            and json.loads(line)["preambleAdoptions"] == 1
        ]
        assert len(records) >= 2, records
        assert records[0]["conceptProofRecords"] > 0, records[0]
        assert all(record["conceptProofReuses"] > 0 for record in records[1:]), records
        # Concrete initializer-effect queries over standard-library instances
        # are analysed once and replayed by every later snapshot.
        assert records[0]["effectQueryRecords"] > 0, records[0]
        assert all(
            record["effectQueryReuses"] > 0 and record["effectQueryRecords"] == 0
            for record in records[1:]
        ), records
    finally:
        if not closed:
            session.close()


def test_opening_unchanged_dependencies_keeps_dependants(executable, root):
    # Opening a file whose editor text is exactly what its dependants already
    # read from disk changes nothing they analysed. A burst of opens therefore
    # costs one analysis per document, while an opened overlay that differs
    # from disk still reanalyses its dependants.
    names = ["open-a", "open-b", "open-d", "open-e"]
    sources = {
        "open-a": "export module open_a;\nexport int open_a() { return 1; }\n",
        "open-b": ('export module open_b;\nimport "open-a.gti";\n'
                   'export int open_b() { return open_a(); }\n'),
        "open-d": "export module open_d;\nexport int open_d() { return 2; }\n",
        "open-e": "export module open_e;\nexport int open_e() { return 3; }\n",
        "open-c": (
            'export module open_c;\n'
            'import "open-b.gti";\nimport "open-d.gti";\n'
            'import "open-e.gti";\n'
            "int open_c() { return open_b() + open_d() + open_e(); }\n"
        ),
    }
    uris = {}
    for name, source in sources.items():
        path = root / f"{name}.gti"
        path.write_text(source, encoding="utf-8")
        uris[name] = path.resolve().as_uri()
    trace_path = root / "open-trace.jsonl"
    trace_path.unlink(missing_ok=True)

    def analyses():
        if not trace_path.exists():
            return []
        return [
            pathlib.Path(record["uri"]).stem
            for record in (
                json.loads(line)
                for line in trace_path.read_text(encoding="utf-8").splitlines(keepends=True)
                if line.endswith("\n")
            )
            if record["kind"] == "analysis"
        ]

    def open_text(name, text):
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uris[name],
                        "languageId": "gti",
                        "version": 1,
                        "text": text,
                    }
                },
            }
        )

    session = LspSession(
        executable,
        environment=dict(os.environ, GTI_LSP_FRONTEND_TRACE=str(trace_path)),
    )
    closed = False
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        burst = ["open-c", "open-a", "open-b", "open-d"]
        for name in burst:
            open_text(name, sources[name])
        published = set()
        while published != {uris[name] for name in burst}:
            message = session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
            )
            published.add(message["params"]["uri"])

        # This overlay differs from disk, so the root that read the disk text
        # must analyse again.
        open_text("open-e", sources["open-e"].replace("return 3", "return 4"))
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uris["open-e"]
        )
        # The unchanged dependent's diagnostics need not be republished.
        # Observe both completed analyses before shutdown cancels pending work.
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            analysed = analyses()
            if analysed.count("open-e") >= 1 and analysed.count("open-c") >= 2:
                break
            time.sleep(0.01)
        session.close()
        closed = True
        analysed = analyses()
        assert sorted(analysed) == sorted(burst + ["open-e", "open-c"]), analysed
    finally:
        if not closed:
            session.close()


def test_duplicate_dependency_diagnostics_keep_include_context(executable, root):
    dependency_path = root / "shared-invalid-dependency.gti"
    first_path = root / "first-diagnostic-root.gti"
    second_path = root / "second-diagnostic-root.gti"
    dependency_source = (
                            'export module shared_invalid_dependency;\n'
                            'export int shared_value() { return 1 }\n'
                        )
    first_source = (
        'import "shared-invalid-dependency.gti";\n'
        "int first_root() { return 1; }\n"
    )
    second_source = (
        'import "shared-invalid-dependency.gti";\n'
        "int second_root() { return 2; }\n"
    )
    dependency_path.write_text(dependency_source, encoding="utf-8")
    first_path.write_text(first_source, encoding="utf-8")
    second_path.write_text(second_source, encoding="utf-8")
    dependency_uri = dependency_path.resolve().as_uri()
    first_uri = first_path.resolve().as_uri()
    second_uri = second_path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"relatedInformation": True}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

        def open_document(uri, source):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": uri,
                            "languageId": "gti",
                            "version": 1,
                            "text": source,
                        }
                    },
                }
            )

        open_document(first_uri, first_source)
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == dependency_uri
            and bool(message["params"]["diagnostics"])
        )

        open_document(second_uri, second_source)
        merged = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == dependency_uri
            and any(
                diagnostic.get("code") == "GTI-P0001"
                and len(diagnostic.get("relatedInformation", [])) == 2
                for diagnostic in message["params"]["diagnostics"]
            )
        )
        diagnostic = next(
            item
            for item in merged["params"]["diagnostics"]
            if item.get("code") == "GTI-P0001"
        )
        include_uris = {
            related["location"]["uri"]
            for related in diagnostic["relatedInformation"]
            if related["message"] == "Imported from here."
        }
        assert include_uris == {first_uri, second_uri}, diagnostic
    finally:
        session.close()


def test_direct_dependency_visibility(executable, root):
    leaf_path = root / "visibility-leaf.gti"
    branch_path = root / "visibility-branch.gti"
    root_path = root / "visibility-root.gti"
    leaf_source = (
                      'export module visibility_leaf;\n'
                      'export int visibility_leaf() { return 1; }\n'
                  )
    branch_source = (
        (
            'export module visibility_branch;\n'
            'import "visibility-leaf.gti";\n'
            'export int visibility_branch() { return visibility_leaf(); }\n'
        )
    )
    root_source = (
        'import "visibility-branch.gti";\n'
        "int main() { return visibility_leaf(); }\n"
    )
    leaf_path.write_text(leaf_source, encoding="utf-8")
    branch_path.write_text(branch_source, encoding="utf-8")
    root_path.write_text(root_source, encoding="utf-8")
    root_uri = root_path.resolve().as_uri()
    leaf_uri = leaf_path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"relatedInformation": True}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": root_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": root_source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == root_uri
            and message["params"].get("version") == 1
            # Ordinary visibility errors precede compiler-validated import advice.
            and any('import "visibility-leaf.gti";' in item["message"]
                    for item in message["params"]["diagnostics"])
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2024"
        )
        assert 'import "visibility-leaf.gti";' in diagnostic["message"]
        assert diagnostic["relatedInformation"][0]["location"]["uri"] == leaf_uri
    finally:
        session.close()


def test_missing_include_and_format_config(executable, root):
    missing_root = root / "missing-include-root.gti"
    missing_dependency = root / "missing-include-never-created.gti"
    missing_dependency.unlink(missing_ok=True)
    missing_source = (
        'import "missing-include-never-created.gti";\n'
        "int main() { return 0; }\n"
    )
    missing_root.write_text(missing_source, encoding="utf-8")
    missing_uri = missing_root.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": missing_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": missing_source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == missing_uri
            and any(
                diagnostic.get("code") == "GTI-I0012"
                for diagnostic in message["params"]["diagnostics"]
            )
        )
        assert publication["params"]["diagnostics"][0]["code"] == "GTI-I0012"
        assert not missing_dependency.exists()
    finally:
        session.close()

    config_root = root / "format-config"
    source_root = config_root / "nested"
    source_root.mkdir(parents=True)
    (config_root / ".gti-format").write_text(
        "BasedOnStyle: GTI\n"
        "IndentWidth: 4\n"
        "UseTab: Never\n"
        "BreakBeforeBraces: Allman\n"
        "PackConstructorInitializers: Never\n"
        "BreakConstructorInitializers: AfterColon\n"
        "ConstructorInitializerIndentWidth: 6\n"
        "SpaceBeforeParens: Never\n"
        "IndentCaseLabels: true\n"
        "AccessModifierOffset: -4\n"
        "MaxEmptyLinesToKeep: 0\n"
        "SpacesBeforeTrailingComments: 3\n"
        "SpaceBeforeAssignmentOperators: false\n"
        "ReferenceAlignment: Right\n",
        encoding="utf-8",
    )
    format_path = source_root / "configured.gti"
    format_source = (
        "class Box{public:int value=0;};uint32 legacy=0;"
        "int inspect(int& value,Box& box){int bits=value&value;// note\n"
        "switch(bits){case 0:return 0;default:if(bits>0&&true||false){"
        "return(bits);}}return bits;}"
        "class Service{int first;int second;"
        "Service(int value):first(value),second(value){}};"
    )
    format_path.write_text(format_source, encoding="utf-8")
    format_uri = format_path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": format_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": format_source,
                    }
                },
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": format_uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        response = session.receive_until(lambda message: message.get("id") == 2)
        formatted = response["result"][0]["newText"]
        assert "class Box\n{\npublic:\n    int value= 0;\n};" in formatted
        assert "uint32_t legacy= 0;" in formatted
        assert "int inspect(int &value, Box &box)\n{" in formatted
        assert "int &value" in formatted
        assert "Box &box" in formatted
        assert "int bits= value & value;   // note" in formatted
        assert "\n        case 0:\n            return 0;" in formatted
        assert "if(bits > 0 && true || false)\n" in formatted
        assert "return (bits);" in formatted
        assert (
            "    Service(int value) :\n"
            "          first(value),\n"
            "          second(value)\n    {}"
        ) in formatted

        (config_root / ".gti-format").write_text(
            "BasedOnStyle: GTI\n", encoding="utf-8"
        )
        declarator_path = source_root / "declarators.gti"
        declarator_source = (
            "T & borrow<T>(T & value){return value;}"
            "T * address<T>(T * value){return value;}"
            "virtual void observe(External & reference,External * pointer);"
            "int combine(int left,int right){return left&right;}"
        )
        declarator_path.write_text(declarator_source, encoding="utf-8")
        declarator_uri = declarator_path.resolve().as_uri()
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": declarator_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": declarator_source,
                    }
                },
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": declarator_uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        default_response = session.receive_until(
            lambda message: message.get("id") == 3
        )
        default_formatted = default_response["result"][0]["newText"]
        assert "T& borrow<T>(T& value)" in default_formatted
        assert "T* address<T>(T* value)" in default_formatted
        assert (
            "observe(External& reference, External* pointer)" in default_formatted
        )
        assert "return left & right;" in default_formatted

        # Configuration changes apply to the same unsaved document without
        # restarting the server; the default must retain packed initializers.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": format_uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        restored = session.receive_until(lambda message: message.get("id") == 4)
        assert "Service(int value) : first(value), second(value) {}" in (
            restored["result"][0]["newText"]
        )
    finally:
        session.close()


def test_init_statement_tooling(executable, root):
    """Init statements keep compiler-owned scope, navigation and diagnostics."""
    source = """int pick(int input) {
  if (int doubled = input * 2; doubled > 4) {
    return doubled;
  } else if (int tripled = doubled + input; tripled > 6) {
    return tripled;
  } else {
    return doubled + 1;
  }
}
int main() {
  switch (int chosen = pick(2); chosen) {
  default:
    return chosen;
  }
}
"""
    if True:
        uri = (pathlib.Path(root) / "init_statements.gti").as_uri()
        session = LspSession(executable)
        next_id = 10

        def request(method, params):
            nonlocal next_id
            next_id += 1
            request_id = next_id
            session.send({"jsonrpc": "2.0", "id": request_id,
                          "method": method, "params": params})
            return session.receive_until(
                lambda message: message.get("id") == request_id)["result"]

        def at(text, offset):
            return {"textDocument": {"uri": uri},
                    "position": lsp_position(text, offset)}

        try:
            session.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                          "params": {"capabilities": {}}})
            session.receive_until(lambda message: message.get("id") == 1)
            session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
            open_document(session, uri, source)

            declaration = source.index("doubled =")
            # The init name resolves from the condition, the then branch, the
            # else-if init and the final else branch.
            uses = [source.index("doubled > 4"),
                    source.index("doubled;"),
                    source.index("doubled + input"),
                    source.index("doubled + 1")]
            for use in uses:
                hover = request("textDocument/hover", at(source, use))
                assert hover and "int32_t" in str(hover), hover
                definition = request("textDocument/definition", at(source, use))
                location = definition[0] if isinstance(definition, list) else definition
                assert location["range"]["start"] == lsp_position(source, declaration), \
                    (use, definition)
            references = request("textDocument/references", {
                **at(source, declaration), "context": {"includeDeclaration": True}})
            assert len(references) == len(uses) + 1, references
            switch_use = source.index("chosen;")
            definition = request("textDocument/definition", at(source, switch_use))
            location = definition[0] if isinstance(definition, list) else definition
            assert location["range"]["start"] == lsp_position(
                source, source.index("chosen =")), definition

            # A use after the statement is outside the init's scope.
            invalid = source.replace("return chosen;\n  }\n}",
                                     "return chosen;\n  }\n  return chosen;\n}")
            session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                          "params": {"textDocument": {"uri": uri, "version": 2},
                                     "contentChanges": [{"text": invalid}]}})
            diagnostics = session.receive_until(
                lambda message: message.get("method") == "textDocument/publishDiagnostics"
                and message["params"].get("version") == 2)["params"]["diagnostics"]
            undefined = [item for item in diagnostics if item.get("code") == "GTI-S2001"]
            assert len(undefined) == 1, diagnostics
            outside = invalid.rindex("chosen;")
            assert undefined[0]["range"]["start"] == lsp_position(invalid, outside), undefined
            assert undefined[0]["range"]["end"] == lsp_position(
                invalid, outside + len("chosen")), undefined

            session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                          "params": {"textDocument": {"uri": uri, "version": 3},
                                     "contentChanges": [{"text": source}]}})
            recovered = session.receive_until(
                lambda message: message.get("method") == "textDocument/publishDiagnostics"
                and message["params"].get("version") == 3)["params"]["diagnostics"]
            assert recovered == [], recovered

            formatted = request("textDocument/formatting", {
                "textDocument": {"uri": uri},
                "options": {"tabSize": 2, "insertSpaces": True}})
            assert formatted == [], formatted
        finally:
            session.close()


def test_semantic_hover(executable, root):
    source = (
        "uint64_t choose(uint64_t value) { return value; }\n"
        "float choose(float value) { return value; }\n"
        "interface Renderable { int render(); };\n"
        "[[no_transfer, unsafe_share]] class Affine { int value = 0; };\n"
        "void relay<Args...>(Args... values) {}\n"
        'int main() { std::print("🙂"); auto inferred = '
        "choose(uint64_t(1)); return 0; }\n"
    )
    path = root / "semantic-hover.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown", "plaintext"]}
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )
        assert initialization["result"]["capabilities"]["hoverProvider"] is True
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        call_offset = source.index("choose(uint64_t", source.index("int main"))
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, call_offset + 1),
                },
            }
        )
        selected = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert selected["contents"]["kind"] == "markdown"
        assert "```gti\nuint64_t choose(uint64_t value)\n```" in selected[
            "contents"
        ]["value"]
        assert "float choose" not in selected["contents"]["value"]
        assert selected["range"] == {
            "start": lsp_position(source, call_offset),
            "end": lsp_position(source, call_offset + len("choose")),
        }

        auto_offset = source.index("auto inferred")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, auto_offset + 1),
                },
            }
        )
        inferred = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert inferred["contents"]["value"].startswith("```gti\nuint64_t\n```")

        emoji_offset = source.index("🙂")
        split_surrogate = lsp_position(source, emoji_offset)
        split_surrogate["character"] += 1
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": split_surrogate,
                },
            }
        )
        assert session.receive_until(lambda message: message.get("id") == 4)[
            "result"
        ] is None

        interface_offset = source.index("Renderable")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, interface_offset + 1),
                },
            }
        )
        interface_hover = session.receive_until(
            lambda message: message.get("id") == 5
        )["result"]
        assert interface_hover["contents"]["value"].startswith(
            "```gti\ninterface Renderable\n```"
        )

        variadic_offset = source.index("relay<Args")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, variadic_offset + 1),
                },
            }
        )
        variadic_hover = session.receive_until(
            lambda message: message.get("id") == 6
        )["result"]
        assert variadic_hover["contents"]["value"].startswith(
            "```gti\nvoid relay<Args...>(Args... values)\n```"
        ), variadic_hover

        capability_offset = source.index("Affine")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 7,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, capability_offset + 1),
                },
            }
        )
        capability_hover = session.receive_until(
            lambda message: message.get("id") == 7
        )["result"]
        assert capability_hover["contents"]["value"].startswith(
            "```gti\nclass Affine\n```"
        )
        assert "*not transfer-capable (explicit opt-out)*" in capability_hover[
            "contents"
        ]["value"]
        assert "*share-capable (unsafe nominal assertion)*" in capability_hover[
            "contents"
        ]["value"]

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 8,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        capability_tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 8)[
                "result"
            ]["data"]
        )
        for attribute in ("no_transfer", "unsafe_share"):
            position = lsp_position(source, source.index(attribute))
            assert capability_tokens[(position["line"], position["character"])][
                "type"
            ] == 14
    finally:
        session.close()


def test_class_scoped_type_alias_tooling(executable, root):
    source = (
        "class Traits {\n"
        "public:\n"
        "  /// The scalar value exposed by Traits.\n"
        "  using value_type = int32_t;\n"
        "  value_type identity(value_type value) { return value; }\n"
        "};\n"
        "using Value = Traits::value_type;\n"
        "int main() { Value value = 7; return value - 7; }\n"
    )
    path = root / "class-scoped-type-alias.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "documentSymbol": {
                                "hierarchicalDocumentSymbolSupport": True
                            },
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        capabilities = initialization["capabilities"]
        assert capabilities["hoverProvider"] is True
        assert capabilities["definitionProvider"] is True
        assert capabilities["documentSymbolProvider"] is True
        token_types = capabilities["semanticTokensProvider"]["legend"][
            "tokenTypes"
        ]
        type_token = token_types.index("type")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        assert not has_error_diagnostics(publication["params"]), publication

        alias_declaration = source.index("value_type = int32_t")
        alias_use = source.index("value_type", source.index("using Value"))
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, alias_use + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert "```gti\nusing Traits::value_type = int32_t\n```" in hover[
            "contents"
        ]["value"], hover
        assert "The scalar value exposed by Traits." in hover["contents"][
            "value"
        ], hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, alias_use + 1),
                },
            }
        )
        definition = session.receive_until(
            lambda message: message.get("id") == 3
        )["result"]
        assert definition == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, alias_declaration),
                "end": lsp_position(
                    source, alias_declaration + len("value_type")
                ),
            },
        }, definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, alias_use + len("val")),
                },
            }
        )
        completion = session.receive_until(
            lambda message: message.get("id") == 4
        )["result"]
        value_type = next(
            item for item in completion["items"] if item["label"] == "value_type"
        )
        assert value_type["kind"] == 18, value_type
        assert value_type["detail"] == "using Traits::value_type = int32_t"

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 5)[
                "result"
            ]["data"]
        )
        for offset in (alias_declaration, alias_use):
            position = lsp_position(source, offset)
            token = tokens[(position["line"], position["character"])]
            assert token["type"] == type_token, token

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/documentSymbol",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        outline = session.receive_until(lambda message: message.get("id") == 6)[
            "result"
        ]
        traits = next(symbol for symbol in outline if symbol["name"] == "Traits")
        assert [(child["name"], child["kind"]) for child in traits["children"]] == [
            ("value_type", 5),
            ("identity", 6),
        ], traits
        assert next(symbol for symbol in outline if symbol["name"] == "Value")[
            "kind"
        ] == 5
    finally:
        session.close()


def test_documentation_hover(executable, root):
    dependency_source = (
        (
            'export module documentation_api;\n'
            'namespace api {\n'
            '/// Calculates an unsigned result.\n'
            '///\n'
            '/// Supports **Markdown**, `code`, and Unicode: résumé 🙂.\n'
            'export uint64_t calculate(uint64_t value) { return value; }\n'
            '/// A value supplied by the API.\n'
            'export class Value {\n'
            'public: Value() = default;\n'
            '  /// Reads this value.\n'
            '  uint64_t read() { return 7; }\n'
            '};\n'
            '}\n'
        )
    )
    dependency_path = root / "documentation-api.gti"
    dependency_path.write_text(dependency_source, encoding="utf-8")
    dependency_uri = dependency_path.resolve().as_uri()
    source = (
        'import "documentation-api.gti";\n'
        "int main() {\n"
        "  uint64_t result = api::calculate(uint64_t(1));\n"
        "  api::Value value = api::Value();\n"
        '  std::println("ready");\n'
        "  return 0;\n"
        "}\n"
    )
    path = root / "documentation-hover.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def hover(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/hover",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        call = source.index("calculate")
        selected = hover(2, call + 1)
        value = selected["contents"]["value"]
        assert value.startswith(
            "```gti\nuint64_t api::calculate(uint64_t value)\n```"
        ), selected
        assert (
            "Calculates an unsigned result.\n\n"
            "Supports **Markdown**, `code`, and Unicode: résumé 🙂."
            in value
        ), selected
        assert selected["range"] == {
            "start": lsp_position(source, call),
            "end": lsp_position(source, call + len("calculate")),
        }

        type_use = source.index("Value value")
        documented_type = hover(3, type_use + 1)
        assert "A value supplied by the API." in documented_type["contents"][
            "value"
        ], documented_type

        println_call = source.index("println")
        standard_library = hover(4, println_call + 1)
        assert (
            "Writes `value` to standard output followed by a newline."
            in standard_library["contents"]["value"]
        ), standard_library

        overlay_source = dependency_source.replace(
            "Calculates an unsigned result.",
            "Updated from the unsaved dependency.",
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": dependency_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": overlay_source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == dependency_uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )
        updated = hover(5, call + 1)
        updated_value = updated["contents"]["value"]
        assert "Updated from the unsaved dependency." in updated_value, updated
        assert "Calculates an unsigned result." not in updated_value, updated

        incomplete_source = source.replace(
            "  return 0;\n", "  int unfinished = ;\n  return 0;\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": incomplete_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and bool(message["params"]["diagnostics"])
        )
        recovered = hover(6, call + 1)
        assert "Updated from the unsaved dependency." in recovered["contents"][
            "value"
        ], recovered
    finally:
        session.close()


def test_documentation_completion_and_signature_help(executable, root):
    source = (
        "/// Calculates an unsigned result.\n"
        "///\n"
        "/// Supports **Markdown**, `code`, and Unicode: résumé 🙂.\n"
        "uint64_t calculate(uint64_t value) { return value; }\n"
        "uint64_t plain(uint64_t value) { return value; }\n"
        "int main() {\n"
        "  uint64_t total = calculate(uint64_t(1)) + plain(uint64_t(2));\n"
        "  return int32_t(total - 3);\n"
        "}\n"
    )
    path = root / "documentation-consumers.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    documented_fragment = (
        "Calculates an unsigned result.\n\n"
        "Supports **Markdown**, `code`, and Unicode: résumé 🙂."
    )

    def run_session(markdown_capabilities):
        capabilities = {"textDocument": {}}
        if markdown_capabilities:
            capabilities["textDocument"] = {
                "completion": {
                    "completionItem": {"documentationFormat": ["markdown"]}
                },
                "signatureHelp": {
                    "signatureInformation": {
                        "documentationFormat": ["markdown"]
                    }
                },
            }
        expected_kind = "markdown" if markdown_capabilities else "plaintext"
        session = LspSession(executable)
        try:
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": 1,
                    "method": "initialize",
                    "params": {"capabilities": capabilities},
                }
            )
            session.receive_until(lambda message: message.get("id") == 1)
            session.send(
                {"jsonrpc": "2.0", "method": "initialized", "params": {}}
            )
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": uri,
                            "languageId": "gti",
                            "version": 1,
                            "text": source,
                        }
                    },
                }
            )
            session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == 1
                and not has_error_diagnostics(message["params"])
            )

            call = source.index("calculate(uint64_t(1))")
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": 2,
                    "method": "textDocument/signatureHelp",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(
                            source, call + len("calculate(")
                        ),
                    },
                }
            )
            help_result = session.receive_until(
                lambda message: message.get("id") == 2
            )["result"]
            signature = help_result["signatures"][0]
            assert signature["label"] == (
                "uint64_t calculate(uint64_t value)"
            ), help_result
            assert signature["documentation"]["kind"] == expected_kind, (
                help_result
            )
            assert documented_fragment in signature["documentation"]["value"], (
                help_result
            )

            def complete_at(request_id, text, marker):
                session.send(
                    {
                        "jsonrpc": "2.0",
                        "method": "textDocument/didChange",
                        "params": {
                            "textDocument": {
                                "uri": uri,
                                "version": request_id,
                            },
                            "contentChanges": [{"text": text}],
                        },
                    }
                )
                offset = text.index(marker) + len(marker)
                session.send(
                    {
                        "jsonrpc": "2.0",
                        "id": request_id,
                        "method": "textDocument/completion",
                        "params": {
                            "textDocument": {"uri": uri},
                            "position": lsp_position(text, offset),
                        },
                    }
                )
                return session.receive_until(
                    lambda message: message.get("id") == request_id
                )["result"]

            documented = complete_at(
                3,
                source.replace("calculate(uint64_t(1))", "calc", 1),
                "= calc",
            )
            documented_item = next(
                item
                for item in documented["items"]
                if item["label"] == "calculate"
            )
            assert documented_item["documentation"]["kind"] == expected_kind, (
                documented_item
            )
            assert (
                documented_fragment
                in documented_item["documentation"]["value"]
            ), documented_item

            undocumented = complete_at(
                4, source.replace("plain(uint64_t(2))", "pla", 1), "+ pla"
            )
            undocumented_item = next(
                item
                for item in undocumented["items"]
                if item["label"] == "plain"
            )
            assert "documentation" not in undocumented_item, undocumented_item
        finally:
            session.close()

    run_session(markdown_capabilities=True)
    run_session(markdown_capabilities=False)


def test_consuming_methods(executable, root):
    source = ("class Builder { public: int take() && { return 1; }  public: Builder() = default; };\n"
              "int main() { return Builder().take() - 1; }\n")
    path = root / "consuming-methods.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                      "params": {"capabilities": {"textDocument": {
                          "publishDiagnostics": {"relatedInformation": True}}}}})
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
                      "params": {"textDocument": {"uri": uri, "languageId": "gti",
                                                   "version": 1, "text": source}}})

        def diagnostics(version):
            return session.receive_until(
                lambda message: message.get("method") == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == version)["params"]

        assert not has_error_diagnostics(diagnostics(1))
        session.send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
                      "params": {"textDocument": {"uri": uri},
                                 "position": {"line": 1, "character": source.splitlines()[1].index("take")}}})
        hover = session.receive_until(lambda message: message.get("id") == 2)
        assert "take() &&" in str(hover["result"]), hover
        invalid = (source.splitlines()[0] + "\n"
                   "int main() { Builder value{}; /* 🧭 */ return value.take(); }\n")
        session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                      "params": {"textDocument": {"uri": uri, "version": 2},
                                 "contentChanges": [{"text": invalid}]}})
        errors = diagnostics(2)["diagnostics"]
        consuming = next(item for item in errors if item.get("code") == "GTI-S2022")
        assert "explicitly moved receiver" in consuming["message"], consuming
        line = invalid.splitlines()[1]
        paren = line.index("take()") + len("take(")
        character = len(line[:paren].encode("utf-16-le")) // 2
        assert consuming["range"] == {
            "start": {"line": 1, "character": character},
            "end": {"line": 1, "character": character + 1},
        }, consuming
        assert consuming.get("relatedInformation"), consuming
        session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                      "params": {"textDocument": {"uri": uri, "version": 3},
                                 "contentChanges": [{"text": source}]}})
        assert not has_error_diagnostics(diagnostics(3))
    finally:
        session.close()


def test_callable_contract_hover(executable, root):
    source = (
        "T map<T, Operation>(T value, Operation operation) {\n"
        "  T result = operation(value);\n"
        "  return operation(result);\n"
        "}\n"
        "int apply_mut<Operation>(int value, mut Operation operation) {\n"
        "  return operation(value);\n"
        "}\n"
        "int dispatch<Operation>(int value, bool flag, Operation operation) {\n"
        "  if (flag) {\n"
        "    return operation(value);\n"
        "  }\n"
        "  return operation(flag);\n"
        "}\n"
        "class MemberMapper<T> {\n"
        "public:\n"
        "  T apply<Operation>(T value, Operation operation) {\n"
        "    return operation(value);\n"
        "  }\n"
        " public: MemberMapper() = default; };\n"
        "class CallableOwner<T> {\n"
        "  T value;\n"
        "public:\n"
        "  CallableOwner(T value) : value(std::move(value)) {}\n"
        "};\n"
        "T relay<T>(T value) { return std::move(value); }\n"
        "CallableOwner<T> own<T>(T value) {\n"
        "  return CallableOwner<T>(std::move(value));\n"
        "}\n"
        "int main() {\n"
        "  auto increment = [](int value) -> int { return value + 1; };\n"
        "  auto owned_operation = []() -> int { return 7; };\n"
        "  auto returned = relay(std::move(owned_operation));\n"
        "  auto retained = own(std::move(returned));\n"
        "  MemberMapper<int> mapper = MemberMapper<int>();\n"
        "  int member_result = mapper.apply(1, increment);\n"
        "  return map(1, increment) + member_result - 4;\n"
        "}\n"
    )
    path = root / "callable-contract-hover.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown", "plaintext"]}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def hover(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/hover",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]["contents"]["value"]

        declared_map = source.index("map<T, Operation>")
        declaration_hover = hover(2, declared_map + 1)
        assert (
            "*confined callable parameter 'operation' (read-only access), "
            "exact signature: read-callable (T) -> T*"
            in declaration_hover
        )

        selected_map = source.index("map(1")
        selected_hover = hover(3, selected_map + 1)
        assert (
            "*confined callable parameter 'operation' (read-only access), "
            "exact signature: read-callable (int32_t) -> int32_t*"
            in selected_hover
        )
        assert "exact signature: read-callable (T) -> T" not in selected_hover

        declared_member = source.index("apply<Operation>")
        declared_member_hover = hover(4, declared_member + 1)
        assert (
            "*confined callable parameter 'operation' (read-only access), "
            "exact signature: read-callable (T) -> T*"
            in declared_member_hover
        )

        selected_member = source.index("mapper.apply") + len("mapper.")
        selected_member_hover = hover(5, selected_member + 1)
        assert (
            "*confined callable parameter 'operation' (read-only access), "
            "exact signature: read-callable (int32_t) -> int32_t*"
            in selected_member_hover
        )
        assert (
            "exact signature: read-callable (T) -> T"
            not in selected_member_hover
        )

        mutable_apply = source.index("apply_mut<Operation>")
        mutable_hover = hover(6, mutable_apply + 1)
        assert (
            "*confined callable parameter 'operation' (mutable access), "
            "exact signature: mut-callable (int32_t) -> int32_t*"
            in mutable_hover
        )

        dispatch = source.index("dispatch<Operation>")
        dispatch_hover = hover(7, dispatch + 1)
        assert (
            "*confined callable parameter 'operation' (read-only access), "
            "exact signatures: read-callable (int32_t) -> int32_t; "
            "read-callable (bool) -> int32_t*"
            in dispatch_hover
        )

        relay = source.index("relay<T>")
        relay_hover = hover(8, relay + 1)
        assert (
            "*owned callable parameter 'value' (explicit ownership move), "
            "exact transport: return T*"
            in relay_hover
        )

        own = source.index("own<T>")
        own_hover = hover(9, own + 1)
        assert (
            "*owned callable parameter 'value' (explicit ownership move), "
            "exact transport: field of CallableOwner<T>*"
            in own_hover
        )

        nested = (
            "int compose<Outer, Inner>(Outer outer, Inner inner, int value) {\n"
            "  /* 🧭 */ return outer(inner(value));\n"
            "}\n"
            "int main() {\n"
            "  auto inner = [](int value) -> double { return 0.5; };\n"
            "  auto outer = [](double value) -> int { return 1; };\n"
            "  return compose(outer, inner, 4);\n"
            "}\n"
        )

        def change(text, version):
            session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                          "params": {"textDocument": {"uri": uri, "version": version},
                                     "contentChanges": [{"text": text}]}})
            return session.receive_until(
                lambda message: message.get("method") == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == version)["params"]

        assert not has_error_diagnostics(change(nested, 2))
        source = nested
        nested_hover = hover(10, source.index("compose") + 1)
        assert "result from selected callable" in nested_hover, nested_hover
        assert "resolved on instantiation" in nested_hover, nested_hover
        invalid = nested.replace("-> double { return 0.5; }", "-> void {}")
        failures = change(invalid, 3)["diagnostics"]
        diagnostic = next(item for item in failures
                          if item.get("code") == "GTI-S2046"
                          and "non-void value" in item["message"])
        start = invalid.index("inner(value)")
        assert diagnostic["range"] == {
            "start": lsp_position(invalid, start),
            "end": lsp_position(invalid, start + len("inner")),
        }, diagnostic
        assert "explicit result binding" in str(diagnostic), diagnostic
        assert not has_error_diagnostics(change(nested, 4))
    finally:
        session.close()


def test_requires_tooling(executable, root):
    source = (
        "import std.functional;\n"
        "concept pairwise<Left, Right> =\n"
        "    std::numeric<Left> && std::numeric<Right> ||\n"
        "    std::integral<Left> && std::integral<Right>;\n"
        "Left choose<std::numeric Left, std::numeric Right>(\n"
        "    Left left, Right right)\n"
        "  requires pairwise<Left, Right> {\n"
        "  return left;\n"
        "}\n"
        "class NumericBox<T> {\n"
        "public:\n"
        "  T doubled(T value)\n"
        "    requires std::integral<T> || std::floating_point<T> {\n"
        "    return T(value + value);\n"
        "  }\n"
        " public: NumericBox() = default; };\n"
        "class positive {\n"
        "public:\n"
        "  bool operator()(int32_t& value) { return value > 0; }\n"
        " public: positive() = default; };\n"
        "bool accepts<Predicate>(int32_t value, mut Predicate predicate)\n"
        "  requires std::predicate<Predicate, int32_t> {\n"
        "  return predicate(value);\n"
        "}\n"
        "int main() {\n"
        "  NumericBox<int> box = NumericBox<int>();\n"
        "  int doubled = box.doubled(2);\n"
        "  bool accepted = accepts(doubled, positive());\n"
        "  return accepted ? choose(doubled, 2) : 1;\n"
        "}\n"
    )
    path = root / "requires-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            },
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def hover(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/hover",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        concept_declaration = source.index("pairwise")
        concept_use = source.index("pairwise", concept_declaration + 1)
        concept_hover = hover(2, concept_use + 1)
        assert concept_hover["contents"]["value"].startswith(
            "```gti\nconcept pairwise<Left, Right> = "
            "std::numeric<Left> && std::numeric<Right> || "
            "std::integral<Left> && std::integral<Right>\n```"
        )

        function_declaration = source.index("choose")
        function_hover = hover(3, function_declaration + 1)
        assert function_hover["contents"]["value"].startswith(
            "```gti\n"
            "Left choose<std::numeric Left, std::numeric Right>("
            "Left left, Right right) requires pairwise<Left, Right>\n```"
        )

        selected_call = source.rindex("choose")
        selected_hover = hover(4, selected_call + 1)
        assert selected_hover["contents"]["value"].startswith(
            "```gti\n"
            "int32_t choose<int32_t, int32_t>(int32_t left, int32_t right) "
            "requires pairwise<int32_t, int32_t>\n```"
        )

        selected_method = source.index("box.doubled") + len("box.")
        selected_method_hover = hover(5, selected_method + 1)
        assert selected_method_hover["contents"]["value"].startswith(
            "```gti\n"
            "int32_t NumericBox::doubled(int32_t value) "
            "requires std::integral<int32_t> || "
            "std::floating_point<int32_t>\n```"
        )

        callable_declaration = source.index("accepts<Predicate>")
        callable_declaration_hover = hover(6, callable_declaration + 1)
        assert callable_declaration_hover["contents"]["value"].startswith(
            "```gti\n"
            "bool accepts<Predicate>(int32_t value, mut Predicate predicate) "
            "requires std::predicate<Predicate, int32_t>\n```"
        )

        callable_call = source.index("accepts(doubled")
        callable_call_hover = hover(7, callable_call + 1)
        assert callable_call_hover["contents"]["value"].startswith(
            "```gti\n"
            "bool accepts<positive>(int32_t value, mut positive predicate) "
            "requires std::predicate<positive, int32_t>\n```"
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 8,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, concept_use + 1),
                },
            }
        )
        definition = session.receive_until(lambda message: message.get("id") == 8)[
            "result"
        ]
        assert definition == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, concept_declaration),
                "end": lsp_position(
                    source, concept_declaration + len("pairwise")
                ),
            },
        }

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 9,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        data = session.receive_until(lambda message: message.get("id") == 9)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(data)

        def token_type_at(offset):
            position = lsp_position(source, offset)
            return tokens[(position["line"], position["character"])]["type"]

        requires = source.index("requires")
        assert token_type_at(requires) == 0
        assert token_type_at(concept_use) == 1
        left_argument = source.index("Left", concept_use)
        right_argument = source.index("Right", left_argument + 1)
        assert token_type_at(left_argument) == 2
        assert token_type_at(right_argument) == 2

        member_completion_source = source.replace("box.doubled(2)", "box.dou")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": member_completion_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )
        member_prefix = member_completion_source.index("box.dou") + len("box.dou")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 10,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(
                        member_completion_source, member_prefix
                    ),
                },
            }
        )
        member_completion = session.receive_until(
            lambda message: message.get("id") == 10
        )["result"]
        doubled = next(
            item
            for item in member_completion["items"]
            if item["label"] == "doubled"
        )
        assert doubled["detail"] == (
            "int32_t NumericBox::doubled(int32_t value) "
            "requires std::integral<int32_t> || "
            "std::floating_point<int32_t>"
        )

        completion_source = source.replace(
            "return accepted ? choose(doubled, 2) : 1;", "return cho;"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": completion_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )
        prefix = completion_source.rindex("cho")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 11,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(completion_source, prefix + 3),
                },
            }
        )
        completion = session.receive_until(lambda message: message.get("id") == 11)[
            "result"
        ]
        choose = next(item for item in completion["items"] if item["label"] == "choose")
        assert choose["detail"] == (
            "Left choose<std::numeric Left, std::numeric Right>("
            "Left left, Right right) requires pairwise<Left, Right>"
        )

        rejected_source = source.replace(
            "  bool accepted = accepts(doubled, positive());\n",
            "  NumericBox<positive> invalid_box = NumericBox<positive>();\n"
            "  positive invalid = invalid_box.doubled(positive());\n"
            "  bool accepted = accepts(doubled, positive());\n",
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": rejected_source}],
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
            and any(
                diagnostic.get("code") == "GTI-S2029"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        disjunction = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2029"
            and "any alternative in the requires clause"
            in diagnostic["message"]
        )
        assert len(disjunction["relatedInformation"]) >= 3, disjunction
        assert disjunction["data"]["phase"] == "semantics", disjunction
        assert disjunction["data"]["hints"], disjunction

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 5},
                    "contentChanges": [{"text": source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 5
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_constructor_local_generic_tooling(executable, root):
    source = (
        "class Box {\n"
        "public:\n"
        "  Box<std::numeric Value>(Value value)\n"
        "    requires std::copyable<Value> {}\n"
        " public: Box() = default; };\n"
        "int main() {\n"
        "  Box value = Box(1);\n"
        "  return 0;\n"
        "}\n"
    )
    path = root / "constructor-local-generic-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]}
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        type_parameter_token = token_types.index("typeParameter")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)

        declaration = source.index("Box<std::numeric")
        construction = source.rindex("Box(1)")
        parameter_declaration = source.index("Value>")
        parameter_type_use = source.index("Value value")
        requirement_use = source.index("Value>", parameter_type_use)

        def request(request_id, method, offset, extra=None):
            params = {
                "textDocument": {"uri": uri},
                "position": lsp_position(source, offset),
            }
            if extra:
                params.update(extra)
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method,
                    "params": params,
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        declared_hover = request(2, "textDocument/hover", declaration + 1)
        assert declared_hover["contents"]["value"].startswith(
            "```gti\n"
            "Box<std::numeric Value>(Value value) "
            "requires std::copyable<Value>\n```"
        ), declared_hover

        selected_hover = request(3, "textDocument/hover", construction + 1)
        selected_signature = (
            "Box::Box<int32_t>(int32_t value) "
            "requires std::copyable<int32_t>"
        )
        assert selected_hover["contents"]["value"].startswith(
            f"```gti\n{selected_signature}\n```"
        ), selected_hover

        definition = request(4, "textDocument/definition", construction + 1)
        assert definition == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, declaration),
                "end": lsp_position(source, declaration + len("Box")),
            },
        }, definition

        references = request(
            5,
            "textDocument/references",
            construction + 1,
            {"context": {"includeDeclaration": True}},
        )
        assert [entry["range"]["start"] for entry in references] == [
            lsp_position(source, declaration),
            lsp_position(source, construction),
        ], references

        parameter_definition = request(
            6, "textDocument/definition", requirement_use + 1
        )
        assert parameter_definition["range"] == {
            "start": lsp_position(source, parameter_declaration),
            "end": lsp_position(
                source, parameter_declaration + len("Value")
            ),
        }, parameter_definition

        parameter_references = request(
            7,
            "textDocument/references",
            parameter_type_use + 1,
            {"context": {"includeDeclaration": True}},
        )
        assert [entry["range"]["start"] for entry in parameter_references] == [
            lsp_position(source, parameter_declaration),
            lsp_position(source, parameter_type_use),
            lsp_position(source, requirement_use),
        ], parameter_references

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 8,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 8)[
                "result"
            ]["data"]
        )
        for offset in (
            parameter_declaration,
            parameter_type_use,
            requirement_use,
        ):
            position = lsp_position(source, offset)
            assert tokens[(position["line"], position["character"])][
                "type"
            ] == type_parameter_token

        signature = request(
            9,
            "textDocument/signatureHelp",
            construction + len("Box("),
        )
        assert signature["signatures"][0]["label"] == selected_signature
        assert signature["signatures"][0]["parameters"] == [
            {"label": "int32_t value"}
        ]

        incomplete = source.replace(
            "requires std::copyable<Value> {}",
            "requires std::copyable<",
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": incomplete}],
                },
            }
        )
        incomplete_publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        assert incomplete_publication["diagnostics"], incomplete_publication

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and not has_error_diagnostics(message["params"])
        )
        recovered_hover = request(10, "textDocument/hover", construction + 1)
        assert selected_signature in recovered_hover["contents"]["value"]
    finally:
        session.close()


def check_escape(publication, source, returned, owner):
    """The lifetime checker shows where the borrow leaves and where its owner is."""
    diagnostic = next(
        item for item in publication["diagnostics"] if item.get("code") == "GTI-S2017"
    )
    assert "A returned borrow does not outlive the function" in diagnostic["message"]
    start = source.index(returned)
    assert diagnostic["range"] == {
        "start": lsp_position(source, start),
        "end": lsp_position(source, start + len(returned)),
    }, diagnostic
    declared = source.index(owner + (")" if owner + ")" in source else " ="))
    assert any(
        related["message"] == f"'{owner}' is destroyed when the function returns."
        and related["location"]["range"]["start"] == lsp_position(source, declared)
        for related in diagnostic["relatedInformation"]
    ), diagnostic


def test_copy_constructible_carrier_provenance_tooling(executable, root):
    valid_source = (
        "class ReadCarrier {\n"
        "public:\n"
        "  int& referent;\n"
        "  mut int shell = 0;\n"
        "  ReadCarrier(int& source) : referent(source) {}\n"
        "};\n"
        "T copy_relay<T>(T value) requires std::copy_constructible<T> {\n"
        "  return value;\n"
        "}\n"
        "int& exact_relay(ReadCarrier carrier) {\n"
        "  return carrier.referent;\n"
        "}\n"
        "int main() {\n"
        "  mut int owner = 1;\n"
        "  ReadCarrier source = ReadCarrier(owner);\n"
        "  ReadCarrier copied = copy_relay(source);\n"
        "  return exact_relay(copied);\n"
        "}\n"
    )
    path = root / "copy-constructible-carrier-provenance.gti"
    path.write_text(valid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            },
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, valid_source)

        call = valid_source.rindex("copy_relay(source)")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(valid_source, call + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert (
            "ReadCarrier copy_relay<ReadCarrier>(ReadCarrier value) "
            "requires std::copy_constructible<ReadCarrier>"
            in hover["contents"]["value"]
        ), hover

        invalid_source = valid_source.replace(
            "return carrier.referent;", "return carrier.shell;"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and any(
                diagnostic.get("code") in ("GTI-S2085", "GTI-S2017")
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        if os.environ.get("GTI_NATIVE_BORROW_CHECK") == "1":
            check_escape(publication, invalid_source, "carrier.shell", "carrier")
        else:
            diagnostic = next(
                item
                for item in publication["diagnostics"]
                if item.get("code") == "GTI-S2085"
            )
            shell = invalid_source.index("carrier.shell") + len("carrier.")
            assert diagnostic["range"] == {
                "start": lsp_position(invalid_source, shell),
                "end": lsp_position(invalid_source, shell + len("shell")),
            }, diagnostic
            assert diagnostic["data"]["phase"] == "semantics", diagnostic
            assert diagnostic["data"]["hints"] == [
                "Return the carrier value itself, or return its one exact stored "
                "referent with the same type; ordinary carrier fields and shell "
                "projections cannot escape."
            ], diagnostic
            assert (
                "projection of the by-value carrier shell"
                in diagnostic["message"]
            ), diagnostic
            assert any(
                related["message"] == "Stored owner dependency enters here."
                for related in diagnostic["relatedInformation"]
            ), diagnostic

        laundered_source = valid_source.replace(
            "int& exact_relay(ReadCarrier carrier) {\n"
            "  return carrier.referent;\n"
            "}\n",
            "int& relay_reference(int& source) { return source; }\n"
            "int& exact_relay(ReadCarrier carrier) {\n"
            "  return relay_reference(carrier.referent);\n"
            "}\n",
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": laundered_source}],
                },
            }
        )
        # RFC 0004: the referent field is a reference in the carrier's
        # region, and an identity relay preserves that region, so the
        # elided result borrows what the carrier borrows (as Rust accepts).
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and not has_error_diagnostics(message["params"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_defaulted_lifecycle_tooling(executable, root):
    source = (
        "class Defaulted {\n"
        "  int value = 7;\n"
        "public:\n"
        "  Defaulted() = default;\n"
        "  ~Defaulted() = default;\n"
        "  int read() { return this.value; }\n"
        "};\n"
        "int main() {\n"
        "  Defaulted value = Defaulted();\n"
        "  return value.read() - 7;\n"
        "}\n"
    )
    path = root / "defaulted-lifecycle-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "documentSymbol": {
                                "hierarchicalDocumentSymbolSupport": True
                            },
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"][
            "semanticTokensProvider"
        ]["legend"]["tokenTypes"]
        method_token = token_types.index("method")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)

        constructor = source.index("Defaulted() = default")
        destructor = source.index("Defaulted", source.index("~Defaulted"))
        construction = source.rindex("Defaulted()")

        def request(request_id, method, offset=None):
            params = {"textDocument": {"uri": uri}}
            if offset is not None:
                params["position"] = lsp_position(source, offset)
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method,
                    "params": params,
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        constructor_hover = request(2, "textDocument/hover", constructor + 1)
        assert constructor_hover["contents"]["value"].startswith(
            "```gti\nDefaulted() = default\n```"
        ), constructor_hover
        destructor_hover = request(3, "textDocument/hover", destructor + 1)
        assert destructor_hover["contents"]["value"].startswith(
            "```gti\nDefaulted::~Defaulted() = default\n```"
        ), destructor_hover
        selected_hover = request(4, "textDocument/hover", construction + 1)
        assert selected_hover["contents"]["value"].startswith(
            "```gti\nDefaulted()\n```"
        ), selected_hover

        definition = request(5, "textDocument/definition", construction + 1)
        assert definition == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, constructor),
                "end": lsp_position(source, constructor + len("Defaulted")),
            },
        }, definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 6)[
                "result"
            ]["data"]
        )
        for offset in (constructor, destructor, construction):
            position = lsp_position(source, offset)
            assert tokens[(position["line"], position["character"])][
                "type"
            ] == method_token

        outline = request(7, "textDocument/documentSymbol")
        defaulted = outline[0]
        assert (defaulted["name"], defaulted["kind"]) == ("Defaulted", 5)
        assert [
            (child["name"], child["kind"], child.get("detail"))
            for child in defaulted["children"]
        ] == [
            ("value", 8, "int32_t value"),
            ("Defaulted", 9, "Defaulted() = default"),
            ("~Defaulted", 6, "Defaulted::~Defaulted() = default"),
            ("read", 6, "int32_t Defaulted::read()"),
        ], defaulted

        incomplete = source.replace(
            "~Defaulted() = default;", "~Defaulted() = default"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": incomplete}],
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        assert publication["diagnostics"], publication

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_constexpr_aggregate_tooling(executable, root):
    source = (
        "import std.memory;\n"
        "constexpr void advance(mut int32_t& value) { value += 1; }\n"
        "struct Point {\n"
        "  mut int32_t coordinate;\n"
        "  constexpr Point(int32_t initial) : coordinate(initial) { this.coordinate += 0; }\n"
        "  constexpr int32_t value() { return this.coordinate; }\n"
        "  constexpr void bump(int32_t amount) mut { this.coordinate += amount; }\n"
        "  constexpr mut int32_t& current() mut { return this.coordinate; }\n"
        "};\n"
        "constexpr int32_t build() { mut Point point = Point(7); "
        "point.bump(2); advance(point.current()); return point.value(); }\n"
        "constexpr Point origin = Point(7);\n"
        "static_assert(origin.value() == 7);\n"
        "static_assert(build() == 10);\n"
        "enum class Phase : uint8_t { idle, active };\n"
        "constexpr void activate(mut Phase& phase) { phase = Phase::active; }\n"
        "constexpr Phase prepare_phase() { mut Phase phase = Phase::idle; "
        "activate(phase); return phase; }\n"
        "static_assert(prepare_phase() == Phase::active);\n"
        "constexpr expected<int, Phase> checked(bool valid) { "
        "if (!valid) { return unexpected(Phase::idle); } return 7; }\n"
        "struct Result { expected<int, Phase> value = checked(true);  public: Result() = default; };\n"
        "constexpr Result result = Result();\n"
        "static_assert(result.value.value() == 7);\n"
        "struct Snapshot { int value; constexpr Snapshot(mut int& input) : "
        "value(input) { input += 1; } };\n"
        "constexpr int capture() { mut int value = 3; Snapshot s = Snapshot(value); "
        "return s.value + value; }\n"
        "static_assert(capture() == 7);\n"
        "struct Cleanup { mut int value; constexpr Cleanup(int value) : value(value) {} "
        "~Cleanup() { int checked = 1 / this.value; } "
        "constexpr operator bool() { return this.value != 0; } };\n"
        "constexpr int cleaned() { auto resource = std::make_unique<Cleanup>(1); "
        "return resource->value; }\n"
        "static_assert(cleaned() == 1);\n"
        "int main() { return origin.value() - 7; }\n"
    )
    path = root / "constexpr-aggregate-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            },
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"][
            "semanticTokensProvider"
        ]["legend"]["tokenTypes"]
        method_token = token_types.index("method")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)

        constructor = source.index("Point", source.index("constexpr Point("))
        construction = source.index("Point(7)")
        method = source.index("value()", source.index("constexpr int32_t"))

        def request(request_id, method_name, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method_name,
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        declared_hover = request(2, "textDocument/hover", constructor + 1)
        assert "constexpr Point(int32_t initial)" in declared_hover["contents"][
            "value"
        ], declared_hover
        selected_hover = request(3, "textDocument/hover", construction + 1)
        assert "constexpr Point(int32_t initial)" in selected_hover["contents"][
            "value"
        ], selected_hover
        method_hover = request(4, "textDocument/hover", method + 1)
        assert "constexpr int32_t Point::value()" in method_hover["contents"][
            "value"
        ], method_hover
        mutable_method = source.index("bump(2)")
        mutable_hover = request(6, "textDocument/hover", mutable_method + 1)
        assert "constexpr void Point::bump(int32_t amount) mut" in mutable_hover[
            "contents"
        ]["value"], mutable_hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 5)[
                "result"
            ]["data"]
        )
        for offset in (constructor, construction):
            position = lsp_position(source, offset)
            assert tokens[(position["line"], position["character"])][
                "type"
            ] == method_token

        invalid = source.replace("constexpr Point(", "Point(", 1)
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid}],
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2057"
            and "not an available constexpr constructor" in item["message"]
        )
        assert diagnostic["data"]["phase"] == "semantics"
        assert diagnostic["data"]["hints"]
        assert diagnostic["relatedInformation"]

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and not has_error_diagnostics(message["params"])
        )
        overflow = source.replace("value += 1", "value += 2147483647", 1)
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": overflow}],
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
        )["params"]
        diagnostic = next(
            item for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2057"
            and "overflow" in item["message"]
        )
        assert diagnostic["data"]["phase"] == "semantics"
        assert diagnostic["range"]["start"] == lsp_position(
            overflow, overflow.index("+=")
        ), diagnostic
        failed_cleanup = source.replace("make_unique<Cleanup>(1)", "make_unique<Cleanup>(0)")
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 5},
                       "contentChanges": [{"text": failed_cleanup}]},
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 5
        )["params"]
        diagnostic = next(item for item in publication["diagnostics"]
                          if item.get("code") == "GTI-S2057" and "zero" in item["message"])
        assert diagnostic["range"]["start"] == lsp_position(
            failed_cleanup, failed_cleanup.index("/ this.value")
        ), diagnostic
        assert diagnostic["data"]["phase"] == "semantics"
        assert diagnostic["relatedInformation"] and diagnostic["data"]["hints"]
    finally:
        session.close()


def test_semantic_definition(executable, root):
    dependency_source = (
        (
            'export module definitions;\n'
            'namespace math {\n'
            'export uint64_t choose(uint64_t value) { return value; }\n'
            'export float choose(float value) { return value; }\n'
            '}\n'
            'export class Box {\n'
            '  int value = 0;\n'
            'public:\n'
            '  Box(int initial) : value(initial) {}\n'
            ' public: Box() = default; };\n'
            'export struct Point { int x = 0;  public: Point() = default; };\n'
            'export enum class Mode { Active };\n'
        )
    )
    dependency_path = root / "definitions.gti"
    dependency_path.write_text(dependency_source, encoding="utf-8")
    source = (
        'import "definitions.gti";\n'
        "namespace calc = math;\n"
        "int main() {\n"
        "  uint64_t result = calc::choose(uint64_t(1));\n"
        "  Box box = Box(1);\n"
        "  Point point = Point();\n"
        "  Mode mode = Mode::Active;\n"
        "  return 0;\n"
        "}\n"
    )
    path = root / "semantic-definition.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        capabilities = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]["capabilities"]
        assert capabilities["definitionProvider"] is True
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def definition(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/definition",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        call = source.index("choose")
        selected = definition(2, call + 1)
        choose_declaration = dependency_source.index("choose(uint64_t")
        assert selected == {
            "uri": dependency_path.resolve().as_uri(),
            "range": {
                "start": lsp_position(dependency_source, choose_declaration),
                "end": lsp_position(
                    dependency_source, choose_declaration + len("choose")
                ),
            },
        }

        alias_use = source.index("calc::")
        namespace_definition = definition(3, alias_use + 1)
        alias_declaration = source.index("calc", source.index("namespace calc"))
        assert namespace_definition["uri"] == path.resolve().as_uri()
        assert namespace_definition["range"]["start"] == lsp_position(
            source, alias_declaration
        )

        alias_target = source.index("math", source.index("namespace calc"))
        target_definition = definition(4, alias_target + 1)
        namespace_declaration = dependency_source.index("math")
        assert target_definition["uri"] == dependency_path.resolve().as_uri()
        assert target_definition["range"]["start"] == lsp_position(
            dependency_source, namespace_declaration
        )

        class_use = source.index("Box box")
        class_definition = definition(5, class_use + 1)
        class_declaration = dependency_source.index(
            "Box", dependency_source.index("class")
        )
        assert class_definition["range"]["start"] == lsp_position(
            dependency_source, class_declaration
        )

        construction = source.index("Box(1)")
        constructor_definition = definition(6, construction + 1)
        constructor_declaration = dependency_source.index("Box(int initial)")
        assert constructor_definition["range"]["start"] == lsp_position(
            dependency_source, constructor_declaration
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 7,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        semantic_data = session.receive_until(
            lambda message: message.get("id") == 7
        )["result"]["data"]
        semantic_tokens = semantic_tokens_by_position(semantic_data)
        namespace_position = lsp_position(source, alias_use)
        call_position = lsp_position(source, call)
        class_position = lsp_position(source, class_use)
        construction_position = lsp_position(source, construction)
        struct_use = source.index("Point point")
        enum_use = source.index("Mode mode")
        enumerator_use = source.index("Active")
        struct_position = lsp_position(source, struct_use)
        enum_position = lsp_position(source, enum_use)
        enumerator_position = lsp_position(source, enumerator_use)
        assert semantic_tokens[
            (namespace_position["line"], namespace_position["character"])
        ]["type"] == 3
        assert semantic_tokens[
            (call_position["line"], call_position["character"])
        ]["type"] == 5
        assert semantic_tokens[
            (class_position["line"], class_position["character"])
        ]["type"] == 4
        assert semantic_tokens[
            (construction_position["line"], construction_position["character"])
        ]["type"] == 6
        assert semantic_tokens[
            (struct_position["line"], struct_position["character"])
        ]["type"] == 17
        assert semantic_tokens[
            (enum_position["line"], enum_position["character"])
        ]["type"] == 18
        assert semantic_tokens[
            (enumerator_position["line"], enumerator_position["character"])
        ]["type"] == 16
    finally:
        session.close()


def test_exact_qualified_specialization_tooling(executable, root):
    source = (
        "namespace demo {\n"
        "class Value<T> { public: int read() { return 1; }  public: Value() = default; };\n"
        "}\n"
        "int exact(demo::Value<int>& value) { return value.read(); }\n"
        "class demo::Value<int> { public: int read() { return 2; }  public: Value() = default; };\n"
        "int fallback(demo::Value<bool>& value) { return value.read(); }\n"
    )
    path = root / "exact-specialization-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {
                                "contentFormat": ["markdown", "plaintext"]
                            },
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            },
                            "documentSymbol": {
                                "hierarchicalDocumentSymbolSupport": True
                            },
                        }
                    }
                },
            }
        )
        capabilities = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]["capabilities"]
        assert capabilities["hoverProvider"] is True
        assert capabilities["definitionProvider"] is True
        assert capabilities["documentSymbolProvider"] is True
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        primary_declaration = source.index("Value<T>")
        specialization_declaration = source.index(
            "Value<int>", source.index("class demo::")
        )
        exact_use = source.index("Value<int>", source.index("int exact"))
        fallback_use = source.index("Value<bool>")

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, exact_use + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert "```gti\ndemo::Value<int32_t>\n```" in hover["contents"][
            "value"
        ], hover

        def definition(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/definition",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        exact_definition = definition(3, exact_use + 1)
        assert exact_definition == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, specialization_declaration),
                "end": lsp_position(
                    source, specialization_declaration + len("Value")
                ),
            },
        }, exact_definition

        fallback_definition = definition(4, fallback_use + 1)
        assert fallback_definition == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, primary_declaration),
                "end": lsp_position(source, primary_declaration + len("Value")),
            },
        }, fallback_definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 20,
                "method": "textDocument/references",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, exact_use + 1),
                    "context": {"includeDeclaration": True},
                },
            }
        )
        exact_references = session.receive_until(
            lambda message: message.get("id") == 20
        )["result"]
        assert [entry["range"]["start"] for entry in exact_references] == [
            lsp_position(source, exact_use),
            lsp_position(source, specialization_declaration),
        ], exact_references
        assert all(entry["uri"] == uri for entry in exact_references)

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 5)[
                "result"
            ]["data"]
        )
        for offset in (specialization_declaration, exact_use, fallback_use):
            position = lsp_position(source, offset)
            assert tokens[(position["line"], position["character"])]["type"] == 4

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/documentSymbol",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        outline = session.receive_until(lambda message: message.get("id") == 6)[
            "result"
        ]
        specialization_symbol = next(
            symbol
            for symbol in outline
            if symbol["name"] == "demo::Value<int32_t>"
        )
        assert specialization_symbol["detail"] == "class demo::Value<int32_t>"

        invalid_source = (
            "namespace duplicate { class Box<T> { public: Box() = default; }; }\n"
            "class duplicate::Box<int> { public: Box() = default; };\n"
            "class duplicate::Box<int> {};\n"
        )
        invalid_path = root / "invalid-exact-specialization-tooling.gti"
        invalid_path.write_text(invalid_source, encoding="utf-8")
        invalid_uri = invalid_path.resolve().as_uri()
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": invalid_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": invalid_source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == invalid_uri
            and message["params"].get("version") == 1
            and any(
                diagnostic.get("code") == "GTI-S2078"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        duplicate = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2078"
        )
        assert "Duplicate exact specialization" in duplicate["message"]
        assert duplicate["data"]["phase"] == "semantics"
        assert duplicate["relatedInformation"]
        assert "fixes" not in duplicate["data"]
    finally:
        session.close()


def test_semantic_completion_and_parameter_tokens(executable, root):
    source = (
        "static int file_value = 1;\n"
        "class Registry { public: static int answer = 42; "
        "static int current() { return answer; }  public: Registry() = default; };\n"
        "namespace math { uint64_t power(uint64_t base, uint64_t exponent) { "
        "return base + exponent; } float power(float base, float exponent) { "
        "return base + exponent; } }\n"
        "int choose(int left, int right) { int local = left; "
        "return left + right + local; }\n"
        "int main() { int observed = Registry::current() + file_value; "
        "return choose(1, 2); }\n"
    )
    path = root / "semantic-completion.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "workspace": {
                            "semanticTokens": {"refreshSupport": True}
                        },
                        "textDocument": {
                            "completion": {
                                "completionItem": {"snippetSupport": True}
                            }
                        },
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]["capabilities"]
        completion_provider = initialization["completionProvider"]
        assert completion_provider["triggerCharacters"] == [".", ">", ":"]
        assert completion_provider["resolveProvider"] is False
        assert initialization["semanticTokensProvider"]["legend"][
            "tokenModifiers"
        ] == [
            "declaration",
            "definition",
            "readonly",
            "defaultLibrary",
            "functionScope",
            "static",
            "inactiveCode",
        ]

        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )
        # Opening a document never asks the client to refresh tokens: the
        # client requests them itself once the document is open.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        semantic_data = session.receive_until(
            lambda message: message.get("id") == 2
        )["result"]["data"]
        semantic_tokens = semantic_tokens_by_position(semantic_data)
        parameter_declaration = source.index("left", source.index("choose"))
        parameter_reference = source.index("left + right")
        local_reference = source.index("local;", source.index("return left"))
        declaration_position = lsp_position(source, parameter_declaration)
        reference_position = lsp_position(source, parameter_reference)
        local_position = lsp_position(source, local_reference)
        declaration_token = semantic_tokens[
            (declaration_position["line"], declaration_position["character"])
        ]
        reference_token = semantic_tokens[
            (reference_position["line"], reference_position["character"])
        ]
        local_token = semantic_tokens[
            (local_position["line"], local_position["character"])
        ]
        assert declaration_token["type"] == 8
        assert declaration_token["modifiers"] & 1
        assert declaration_token["modifiers"] & 16
        assert reference_token["type"] == 8
        assert reference_token["modifiers"] & 16
        assert not reference_token["modifiers"] & 1
        assert local_token["type"] == 7
        assert local_token["modifiers"] & 16
        static_global = lsp_position(source, source.index("file_value"))
        static_field = lsp_position(source, source.index("answer"))
        static_method = lsp_position(source, source.index("current"))
        assert semantic_tokens[
            (static_global["line"], static_global["character"])
        ]["modifiers"] & 32
        assert semantic_tokens[
            (static_field["line"], static_field["character"])
        ]["modifiers"] & 32
        assert semantic_tokens[
            (static_method["line"], static_method["character"])
        ]["modifiers"] & 32
        scope_operator = lsp_position(source, source.index("::"))
        assert (
            scope_operator["line"],
            scope_operator["character"],
        ) not in semantic_tokens

        local_source = source.replace("int local = left;", "int local = left; int sink = loc;")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": local_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )
        local_prefix = local_source.index("loc;", local_source.index("sink"))
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(local_source, local_prefix + 3),
                },
            }
        )
        local_completion = session.receive_until(
            lambda message: message.get("id") == 3
        )["result"]
        local_item = next(
            item for item in local_completion["items"] if item["label"] == "local"
        )
        assert local_item["kind"] == 6
        assert local_item["detail"] == "int32_t local"
        assert local_item["textEdit"] == {
            "range": {
                "start": lsp_position(local_source, local_prefix),
                "end": lsp_position(local_source, local_prefix + 3),
            },
            "newText": "local",
        }

        namespace_source = source + (
            "uint64_t unfinished() {\n"
            "  uint64_t result = math::\n"
            "}\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": namespace_source}],
                },
            }
        )
        namespace_diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]["diagnostics"]
        assert any(
            diagnostic.get("code") == "GTI-S2031"
            for diagnostic in namespace_diagnostics
        ), namespace_diagnostics
        namespace_prefix = namespace_source.rindex("math::") + len("math::")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(namespace_source, namespace_prefix),
                },
            }
        )
        namespace_completion = session.receive_until(
            lambda message: message.get("id") == 4
        )["result"]
        power_items = [
            item
            for item in namespace_completion["items"]
            if item["label"] == "power"
        ]
        assert len(power_items) == 2
        assert all(item["kind"] == 3 for item in power_items)
        assert any("math::power" in item["detail"] for item in power_items)
        assert all(item["insertTextFormat"] == 2 for item in power_items)
        assert any("${1:base}" in item["textEdit"]["newText"] for item in power_items)

        class_source = source.replace("Registry::current()", "Registry::cu")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": class_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
        )
        class_prefix = class_source.index("cu", class_source.index("Registry::cu"))
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(class_source, class_prefix + 2),
                },
            }
        )
        class_completion = session.receive_until(
            lambda message: message.get("id") == 5
        )["result"]
        current_item = next(
            item
            for item in class_completion["items"]
            if item["label"] == "current"
        )
        assert current_item["kind"] == 2
        assert current_item["detail"].startswith("static int32_t Registry::current")
    finally:
        session.close()


def test_io_tooling_boundary(executable, root):
    source = (
        "import std.cstdio;\n"
        "int main() {\n"
        "  char code_unit = char(uint8_t(65));\n"
        '  mut auto opened = std::fopen("input.csv", std::file_mode::read);\n'
        "  if (code_unit != 'A' or opened) { return 1; }\n"
        "  return 0;\n"
        "}\n"
    )
    path = root / "io-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True},
                            "completion": {
                                "completionItem": {"snippetSupport": True}
                            },
                            "hover": {
                                "contentFormat": ["markdown", "plaintext"]
                            },
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"]),
            timeout=20,
        )

        scope = source.index("std::fopen") + len("std::")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, scope),
                },
            }
        )
        completion = session.receive_until(
            lambda message: message.get("id") == 2
        )["result"]
        labels = {item["label"] for item in completion["items"]}
        assert {
            "FILE",
            "file_mode",
            "fopen",
            "fread",
            "fseek",
            "fwrite",
            "read_stdin_some",
            "try_write_stderr",
        } <= labels, labels

        function = source.index("fopen")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, function + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert "std::fopen" in hover["contents"]["value"], hover
        assert "file_mode" in hover["contents"]["value"], hover

        private_source = source.replace(
            "  return 0;",
            "  int64_t hidden = "
            "gti_internal::runtime::gti_rt_open_file_v1;\n"
            "  return 0;",
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": private_source}],
                },
            }
        )
        diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2,
            timeout=20,
        )["params"]["diagnostics"]
        private = next(
            diagnostic
            for diagnostic in diagnostics
            if diagnostic.get("code") == "GTI-S2058"
        )
        assert "gti_internal::runtime::gti_rt_open_file_v1" in private["message"]
    finally:
        session.close()


def test_compiler_private_tooling_boundary(executable, root):
    source = (
        "import std.memory;\n"
        "namespace hidden = gti_internal;\n"
        "int main() {\n"
        "  int value = 1;\n"
        "  int moved = std::move(value);\n"
        "  std::allocator allocator = std::allocator();\n"
        "  auto public_arena = std::try_make_arena<int32_t>(std::size_t(0));\n"
        "  int public_completion_probe = std::mo;\n"
        "  int allocator_completion_probe = std::al;\n"
        "  int arena_completion_probe = std::ar;\n"
        "  int pool_completion_probe = std::po;\n"
        "  int direct_probe = gti_internal::text_view_from_address;\n"
        "  int alias_probe = hidden::text_view_from_address;\n"
        "  int private_completion_probe = gti_internal::sto;\n"
        "  return moved;\n"
        "}\n"
    )
    path = root / "compiler-private-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True},
                            "completion": {
                                "completionItem": {"snippetSupport": True}
                            },
                            "hover": {
                                "contentFormat": ["markdown", "plaintext"]
                            },
                        }
                    }
                },
            }
        )
        capabilities = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]["capabilities"]
        assert capabilities["completionProvider"]
        assert capabilities["definitionProvider"] is True
        assert capabilities["hoverProvider"] is True
        assert capabilities["semanticTokensProvider"]

        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )["params"]
        private_diagnostics = [
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2058"
        ]
        private_diagnostics_by_start = {
            (
                diagnostic["range"]["start"]["line"],
                diagnostic["range"]["start"]["character"],
            ): diagnostic
            for diagnostic in private_diagnostics
        }
        alias_target = source.index("gti_internal")
        direct_root = source.index("gti_internal", alias_target + 1)
        alias_use = source.index("hidden::")
        private_completion_root = source.index(
            "gti_internal", direct_root + len("gti_internal")
        )
        for offset, private_name in (
            (alias_target, "gti_internal"),
            (direct_root, "gti_internal::text_view_from_address"),
            (alias_use, "hidden::text_view_from_address"),
            (private_completion_root, "gti_internal::sto"),
        ):
            position = lsp_position(source, offset)
            diagnostic = private_diagnostics_by_start[
                (position["line"], position["character"])
            ]
            assert diagnostic["message"].splitlines()[0] == (
                f"Compiler-private name '{private_name}' is unavailable to "
                "application source."
            ), diagnostic

        direct_leaf = source.index("text_view_from_address", direct_root)
        alias_leaf = source.index("text_view_from_address", direct_leaf + 1)

        def semantic_request(request_id, method, offset, request_uri=uri,
                             request_source=source):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method,
                    "params": {
                        "textDocument": {"uri": request_uri},
                        "position": lsp_position(request_source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        assert semantic_request(2, "textDocument/hover", direct_leaf + 1) is None
        assert (
            semantic_request(3, "textDocument/definition", direct_leaf + 1)
            is None
        )
        assert semantic_request(4, "textDocument/hover", alias_leaf + 1) is None
        assert (
            semantic_request(5, "textDocument/definition", alias_leaf + 1)
            is None
        )

        private_prefix = source.index("sto;", private_completion_root)
        private_completion = semantic_request(
            6,
            "textDocument/completion",
            private_prefix + len("sto"),
        )
        assert private_completion["items"] == []

        public_prefix = source.index("mo;", source.index("public_completion_probe"))
        public_completion = semantic_request(
            7,
            "textDocument/completion",
            public_prefix + len("mo"),
        )
        move_item = next(
            item for item in public_completion["items"] if item["label"] == "move"
        )
        assert "std::move" in move_item["detail"]

        public_move = source.index("move(value)")
        public_hover = semantic_request(8, "textDocument/hover", public_move + 1)
        assert "std::move" in public_hover["contents"]["value"]
        public_definition = semantic_request(
            9, "textDocument/definition", public_move + 1
        )
        assert public_definition is not None
        assert public_definition["uri"] != uri

        allocator_prefix = source.index(
            "al;", source.index("allocator_completion_probe")
        )
        allocator_completion = semantic_request(
            10,
            "textDocument/completion",
            allocator_prefix + len("al"),
        )
        allocator_labels = {
            item["label"] for item in allocator_completion["items"]
        }
        assert {"alignment", "alloc_errc", "allocator"} <= allocator_labels

        public_allocator = source.index("allocator allocator")
        allocator_hover = semantic_request(
            11, "textDocument/hover", public_allocator + 1
        )
        assert "std::allocator" in allocator_hover["contents"]["value"]
        allocator_definition = semantic_request(
            12, "textDocument/definition", public_allocator + 1
        )
        assert allocator_definition is not None
        assert allocator_definition["uri"] != uri

        arena_prefix = source.index("ar;", source.index("arena_completion_probe"))
        arena_completion = semantic_request(
            13, "textDocument/completion", arena_prefix + len("ar")
        )
        assert {"arena", "arena_errc"} <= {
            item["label"] for item in arena_completion["items"]
        }

        pool_prefix = source.index("po;", source.index("pool_completion_probe"))
        pool_completion = semantic_request(
            14, "textDocument/completion", pool_prefix + len("po")
        )
        assert {"pool", "pool_errc"} <= {
            item["label"] for item in pool_completion["items"]
        }

        public_arena_factory = source.index("try_make_arena")
        arena_hover = semantic_request(
            15, "textDocument/hover", public_arena_factory + 1
        )
        assert "std::try_make_arena" in arena_hover["contents"]["value"]

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 16,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        semantic_data = session.receive_until(
            lambda message: message.get("id") == 16
        )["result"]["data"]
        semantic_tokens = semantic_tokens_by_position(semantic_data)
        for offset in (
            alias_target,
            direct_root,
            direct_leaf,
            alias_use,
            alias_leaf,
            private_completion_root,
            private_prefix,
        ):
            position = lsp_position(source, offset)
            assert (
                position["line"],
                position["character"],
            ) not in semantic_tokens

        public_move_position = lsp_position(source, public_move)
        public_move_token = semantic_tokens[
            (public_move_position["line"], public_move_position["character"])
        ]
        assert public_move_token["type"] == 5
        assert public_move_token["modifiers"] & 8

        stdlib_path = (
            discover_standard_library_root(executable) / "std" / "detail" / "memory_core.gti"
        )
        if stdlib_path.is_file():
            stdlib_source = stdlib_path.read_text(encoding="utf-8")
            stdlib_uri = stdlib_path.resolve().as_uri()
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": stdlib_uri,
                            "languageId": "gti",
                            "version": 1,
                            "text": stdlib_source,
                        }
                    },
                }
            )
            stdlib_publication = session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == stdlib_uri
                and message["params"].get("version") == 1
            )["params"]
            assert not any(
                diagnostic.get("code") == "GTI-S2058"
                for diagnostic in stdlib_publication["diagnostics"]
            )
            private_call = stdlib_source.index("text_view_from_address(address")
            trusted_hover = semantic_request(
                17,
                "textDocument/hover",
                private_call + 1,
                stdlib_uri,
                stdlib_source,
            )
            assert "gti_internal::text_view_from_address" in trusted_hover[
                "contents"
            ]["value"]
            trusted_definition = semantic_request(
                18,
                "textDocument/definition",
                private_call + 1,
                stdlib_uri,
                stdlib_source,
            )
            assert trusted_definition is not None
            capability_path = stdlib_path.with_name("memory_capabilities.gti")
            capability_source = capability_path.read_text(encoding="utf-8")
            assert trusted_definition["uri"] == capability_path.resolve().as_uri()
            private_declaration = capability_source.index("text_view_from_address<Owner>")
            assert trusted_definition["range"]["start"]["line"] == (
                lsp_position(capability_source, private_declaration)["line"]
            )
    finally:
        session.close()


def test_atomic_tooling(executable, root):
    project = root / "atomic-lsp"
    path = project / "src/main.gti"
    path.parent.mkdir(parents=True)
    source = (
        "import std.atomic;\n"
        "std::atomic<int32_t> counter{0};\n"
        "int main() {\n"
        "  counter.store(1, std::memory_order_release());\n"
        "  int32_t prior = counter.exchange(2);\n"
        "  int32_t fetched = counter.fetch_add(1);\n"
        "  auto changed = counter.compare_exchange_strong(3, 4);\n"
        "  counter.wait(0, std::memory_order_acquire());\n"
        "  counter.notify_one();\n"
        "  counter.notify_all();\n"
        "  return counter.load(std::memory_order_acquire()) == 4 && "
        "changed.exchanged() && prior == 1 && fetched == 2 ? 0 : 1;\n"
        "}\n"
    )
    path.write_text(source, encoding="utf-8")
    project.joinpath("gti.toml").write_text(
        "manifest-version = 1\n\n"
        "[package]\n"
        'name = "atomic_lsp"\n'
        'version = "0.1.0"\n\n'
        "[targets.atomic_lsp]\n"
        'kind = "executable"\n'
        'root = "src/main.gti"\n\n'
        "[profiles.dev]\n"
        'execution-profile = "concurrent"\n',
        encoding="utf-8",
    )
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "rootUri": project.resolve().as_uri(),
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "completion": {
                                "completionItem": {"snippetSupport": True}
                            },
                        }
                    },
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def position_request(request_id, method, offset, text=source):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method,
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(text, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        type_use = source.index("atomic<int32_t>")
        type_hover = position_request(2, "textDocument/hover", type_use + 1)
        assert "share-safe atomic bool or fixed-width integer" in type_hover[
            "contents"
        ]["value"]
        definition = position_request(3, "textDocument/definition", type_use + 1)
        assert definition is not None
        assert definition["uri"].endswith("/stdlib/std/atomic.gti")

        load_use = source.index("load(")
        load_hover = position_request(4, "textDocument/hover", load_use + 1)
        assert "Returns the current value with acquire ordering" in load_hover[
            "contents"
        ]["value"]
        fetch_use = source.index("fetch_add(")
        fetch_hover = position_request(11, "textDocument/hover", fetch_use + 1)
        assert "Atomically adds" in fetch_hover["contents"]["value"]
        order_use = source.index("memory_order_release")
        order_hover = position_request(9, "textDocument/hover", order_use + 1)
        assert "Static tag selecting release atomic ordering" in order_hover[
            "contents"
        ]["value"], order_hover
        order_definition = position_request(
            10, "textDocument/definition", order_use + 1
        )
        assert order_definition is not None
        assert order_definition["uri"].endswith("/stdlib/std/atomic.gti")

        for request_id, name in ((20, "wait"), (21, "notify_one"), (22, "notify_all")):
            offset = source.index("counter." + name + "(") + len("counter.")
            hover = position_request(request_id, "textDocument/hover", offset + 1)
            assert name in hover["contents"]["value"], hover
            definition = position_request(request_id + 10, "textDocument/definition", offset + 1)
            assert definition["uri"].endswith("/stdlib/std/atomic.gti"), definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 5)[
                "result"
            ]["data"]
        )
        for offset, expected_type in (
            (type_use, 4),
            (source.index("store("), 6),
            (source.index("exchange("), 6),
            (fetch_use, 6),
            (source.index("compare_exchange_strong("), 6),
            (source.index("wait("), 6),
            (source.index("notify_one("), 6),
            (source.index("notify_all("), 6),
            (load_use, 6),
            (order_use, 6),
        ):
            position = lsp_position(source, offset)
            actual_type = tokens[(position["line"], position["character"])][
                "type"
            ]
            assert actual_type == expected_type, (offset, actual_type, tokens)

        completion_source = source.replace(
            "counter.fetch_add(1)", "counter.fe"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": completion_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )
        prefix = completion_source.index("counter.fe") + len("counter.fe")
        completion = position_request(
            6, "textDocument/completion", prefix, completion_source
        )
        fetch_item = next(
            item for item in completion["items"] if item["label"] == "fetch_add"
        )
        assert "fetch_add" in fetch_item["detail"]

        private_source = (
            "import std.atomic;\n"
            "int main() {\n"
            "  gti_internal::atomic_storage<int32_t> storage{1};\n"
            "  int32_t probe = gti_internal::atomic_;\n"
            "  return probe;\n"
            "}\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": private_source}],
                },
            }
        )
        private_diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]["diagnostics"]
        assert any(
            diagnostic.get("code") == "GTI-S2058"
            for diagnostic in private_diagnostics
        )
        private_storage = private_source.index("atomic_storage")
        assert (
            position_request(
                7, "textDocument/hover", private_storage + 1, private_source
            )
            is None
        )
        private_prefix = private_source.index("atomic_;") + len("atomic_")
        private_completion = position_request(
            8, "textDocument/completion", private_prefix, private_source
        )
        assert private_completion["items"] == []
    finally:
        session.close()

    session = LspSession(executable, ["--execution-profile", "single-threaded"])
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "rootUri": project.resolve().as_uri(),
                    "capabilities": {},
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )["params"]["diagnostics"]
        assert any(
            diagnostic.get("code") == "GTI-S2084"
            and "concurrent execution profile" in diagnostic["message"]
            for diagnostic in diagnostics
        )
    finally:
        session.close()


def test_mutex_tooling(executable, root):
    project = root / "mutex-lsp"
    path = project / "src/main.gti"
    path.parent.mkdir(parents=True)
    source = (
        "import std.mutex;\n"
        "std::mutex<int32_t> counter{0};\n"
        "int main() {\n"
        "  {\n"
        "    mut std::mutex_guard<int32_t> guard = counter.lock();\n"
        "    mut int32_t& current = guard.get();\n"
        "    current = current + 1;\n"
        "  }\n"
        "  std::mutex_guard<int32_t> final_guard = counter.lock();\n"
        "  return final_guard.get() == 1 ? 0 : 1;\n"
        "}\n"
    )
    path.write_text(source, encoding="utf-8")
    project.joinpath("gti.toml").write_text(
        "manifest-version = 1\n\n"
        "[package]\n"
        'name = "mutex_lsp"\n'
        'version = "0.1.0"\n\n'
        "[targets.mutex_lsp]\n"
        'kind = "executable"\n'
        'root = "src/main.gti"\n\n'
        "[profiles.dev]\n"
        'execution-profile = "concurrent"\n',
        encoding="utf-8",
    )
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "rootUri": project.resolve().as_uri(),
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "completion": {
                                "completionItem": {"snippetSupport": True}
                            },
                        }
                    },
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def position_request(request_id, method, offset, text=source):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method,
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(text, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        mutex_use = source.index("mutex<int32_t>")
        mutex_hover = position_request(2, "textDocument/hover", mutex_use + 1)
        assert "move-only synchronization owner" in mutex_hover["contents"][
            "value"
        ]
        mutex_definition = position_request(
            3, "textDocument/definition", mutex_use + 1
        )
        assert mutex_definition is not None
        assert mutex_definition["uri"].endswith("/stdlib/std/mutex.gti")

        guard_use = source.index("mutex_guard<int32_t>")
        guard_hover = position_request(4, "textDocument/hover", guard_use + 1)
        assert "move-only scoped exclusive loan" in guard_hover["contents"][
            "value"
        ]
        lock_use = source.index("lock()")
        lock_hover = position_request(5, "textDocument/hover", lock_use + 1)
        assert "Acquires the mutex" in lock_hover["contents"]["value"]

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 6)[
                "result"
            ]["data"]
        )
        for offset, expected_type in (
            (mutex_use, 4),
            (guard_use, 4),
            (lock_use, 6),
            (source.index("get()"), 6),
        ):
            position = lsp_position(source, offset)
            assert tokens[(position["line"], position["character"])][
                "type"
            ] == expected_type

        completion_source = source.replace("guard.get()", "guard.ge")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": completion_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )
        prefix = completion_source.index("guard.ge") + len("guard.ge")
        completion = position_request(
            7, "textDocument/completion", prefix, completion_source
        )
        get_item = next(
            item for item in completion["items"] if item["label"] == "get"
        )
        assert "get" in get_item["detail"]

        private_source = (
            "import std.mutex;\n"
            "int main() {\n"
            "  gti_internal::mutex_storage<int32_t> storage{1};\n"
            "  int32_t probe = gti_internal::mutex_;\n"
            "  return probe;\n"
            "}\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": private_source}],
                },
            }
        )
        private_diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]["diagnostics"]
        assert any(
            diagnostic.get("code") == "GTI-S2058"
            for diagnostic in private_diagnostics
        )
        private_storage = private_source.index("mutex_storage")
        assert (
            position_request(
                8, "textDocument/hover", private_storage + 1, private_source
            )
            is None
        )
        private_prefix = private_source.index("mutex_;") + len("mutex_")
        private_completion = position_request(
            9, "textDocument/completion", private_prefix, private_source
        )
        assert private_completion["items"] == []
    finally:
        session.close()

    session = LspSession(executable, ["--execution-profile", "single-threaded"])
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "rootUri": project.resolve().as_uri(),
                    "capabilities": {},
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )["params"]["diagnostics"]
        assert any(
            diagnostic.get("code") == "GTI-S2084"
            and "concurrent execution profile" in diagnostic["message"]
            for diagnostic in diagnostics
        )
    finally:
        session.close()


def test_managed_thread_tooling(executable, root):
    project = root / "managed-thread-lsp"
    path = project / "src/main.gti"
    path.parent.mkdir(parents=True)
    source = (
        "import std.thread;\n"
        "int main() {\n"
        "  auto started = std::thread::start([]() -> void {});\n"
        "  if (!started.has_value()) { return 1; }\n"
        "  mut std::thread worker = std::move(started).value();\n"
        "  bool was_joinable = worker.joinable();\n"
        "  auto joined = worker.join();\n"
        "  if (!joined.has_value() || !was_joinable) { return 2; }\n"
        "  mut std::thread_result<int32_t> result_worker =\n"
        "      std::thread_result<int32_t>();\n"
        "  auto result_started = result_worker.start(\n"
        "      []() -> int32_t { return 42; });\n"
        "  if (!result_started.has_value()) { return 3; }\n"
        "  auto result_joined = result_worker.join();\n"
        "  if (!result_joined.has_value()) { return 4; }\n"
        "  return 0;\n"
        "}\n"
    )
    path.write_text(source, encoding="utf-8")
    project.joinpath("gti.toml").write_text(
        "manifest-version = 1\n\n"
        "[package]\n"
        'name = "managed_thread_lsp"\n'
        'version = "0.1.0"\n\n'
        "[targets.managed_thread_lsp]\n"
        'kind = "executable"\n'
        'root = "src/main.gti"\n\n'
        "[profiles.dev]\n"
        'execution-profile = "concurrent"\n',
        encoding="utf-8",
    )
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "rootUri": project.resolve().as_uri(),
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "completion": {
                                "completionItem": {"snippetSupport": True}
                            },
                        }
                    },
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def position_request(request_id, method, offset, text=source):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method,
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(text, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        type_use = source.index("thread worker")
        type_hover = position_request(2, "textDocument/hover", type_use + 1)
        assert "move-only managed thread" in type_hover["contents"]["value"]
        definition = position_request(
            3, "textDocument/definition", type_use + 1
        )
        assert definition is not None
        assert definition["uri"].endswith("/stdlib/std/thread.gti")

        start_use = source.index("start(")
        start_hover = position_request(4, "textDocument/hover", start_use + 1)
        assert "Starts one consumed, transfer-safe exact `void()` task." in (
            start_hover["contents"]["value"]
        )

        result_type_use = source.index("thread_result<int32_t>")
        result_type_hover = position_request(
            10, "textDocument/hover", result_type_use + 1
        )
        assert "explicit join returns one owned result" in (
            result_type_hover["contents"]["value"]
        )
        result_definition = position_request(
            11, "textDocument/definition", result_type_use + 1
        )
        assert result_definition is not None
        assert result_definition["uri"].endswith("/stdlib/std/thread.gti")

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 5)[
                "result"
            ]["data"]
        )
        for offset, expected_type in (
            (type_use, 4),
            (start_use, 6),
            (source.index("joinable()"), 6),
            (source.index("join();"), 6),
            (result_type_use, 4),
            (source.index("result_worker.start") + len("result_worker."), 6),
            (source.index("result_worker.join") + len("result_worker."), 6),
        ):
            position = lsp_position(source, offset)
            assert tokens[(position["line"], position["character"])][
                "type"
            ] == expected_type

        completion_source = source.replace("std::thread::start", "std::thread::st")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": completion_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )
        prefix = completion_source.index("::st") + len("::st")
        completion = position_request(
            6, "textDocument/completion", prefix, completion_source
        )
        start_item = next(
            item for item in completion["items"] if item["label"] == "start"
        )
        assert "std::thread::start" in start_item["detail"]

        private_source = (
            "int main() {\n"
            "  gti_internal::thread_handle handle;\n"
            "  int probe = gti_internal::thread_;\n"
            "  return 0;\n"
            "}\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": private_source}],
                },
            }
        )
        private_diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]["diagnostics"]
        assert any(
            diagnostic.get("code") == "GTI-S2058"
            for diagnostic in private_diagnostics
        )
        private_handle = private_source.index("thread_handle")
        assert (
            position_request(
                7, "textDocument/hover", private_handle + 1, private_source
            )
            is None
        )
        assert (
            position_request(
                8, "textDocument/definition", private_handle + 1, private_source
            )
            is None
        )
        private_prefix = private_source.index("thread_;") + len("thread_")
        private_completion = position_request(
            9, "textDocument/completion", private_prefix, private_source
        )
        assert private_completion["items"] == []
    finally:
        session.close()

    session = LspSession(
        executable, ["--execution-profile", "single-threaded"]
    )
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "rootUri": project.resolve().as_uri(),
                    "capabilities": {},
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send(
            {"jsonrpc": "2.0", "method": "initialized", "params": {}}
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )["params"]["diagnostics"]
        assert any(
            diagnostic.get("code") == "GTI-S2084"
            and "concurrent execution profile" in diagnostic["message"]
            for diagnostic in diagnostics
        )
    finally:
        session.close()


def test_standalone_managed_thread_profile(executable, root):
    path = root / "standalone-managed-thread.gti"
    source = (
        "import std.thread;\n"
        "int main() {\n"
        "  auto started = std::thread::start([]() -> void {});\n"
        "  if (!started.has_value()) { return 1; }\n"
        "  return 0;\n"
        "}\n"
    )
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    def analyze(arguments):
        session = LspSession(executable, arguments)
        try:
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": 1,
                    "method": "initialize",
                    "params": {
                        "rootUri": root.resolve().as_uri(),
                        "capabilities": {},
                    },
                }
            )
            session.receive_until(lambda message: message.get("id") == 1)
            session.send(
                {"jsonrpc": "2.0", "method": "initialized", "params": {}}
            )
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": uri,
                            "languageId": "gti",
                            "version": 1,
                            "text": source,
                        }
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == 1
            )["params"]["diagnostics"]
        finally:
            session.close()

    default_diagnostics = analyze([])
    assert any(
        diagnostic.get("code") == "GTI-S2084"
        and "concurrent execution profile" in diagnostic["message"]
        for diagnostic in default_diagnostics
    )
    concurrent = analyze(["--execution-profile", "concurrent"])
    assert concurrent == [], concurrent


def test_diagnostic_code_actions(executable, root):
    source = 'int main() { std::print("🙂"); int value = 1 return 0; }\n'
    corrected_source = 'int main() { std::print("🙂"); int value = 1; return 0; }\n'
    path = root / "code-actions.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "workspace": {
                            "workspaceEdit": {"documentChanges": True}
                        },
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True},
                            "codeAction": {
                                "isPreferredSupport": True,
                                "codeActionLiteralSupport": {
                                    "codeActionKind": {
                                        "valueSet": ["quickfix"]
                                    }
                                }
                            }
                        },
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        assert initialization["capabilities"]["codeActionProvider"] == {
            "codeActionKinds": ["quickfix"],
            "resolveProvider": False,
        }
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and bool(message["params"]["diagnostics"])
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("data", {}).get("fixes")
        )
        assert diagnostic["data"]["phase"] == "parsing"
        fix = diagnostic["data"]["fixes"][0]
        assert fix["range"]["start"] == lsp_position(
            source, source.index("return")
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": diagnostic["range"],
                    "context": {
                        "diagnostics": [diagnostic],
                        "only": ["quickfix"],
                        "triggerKind": 1,
                    },
                },
            }
        )
        actions = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert len(actions) == 1, actions
        action = actions[0]
        assert action["title"] == fix["message"]
        assert action["kind"] == "quickfix"
        assert action["isPreferred"] is False
        assert action["diagnostics"][0]["code"] == diagnostic["code"]
        document_edit = action["edit"]["documentChanges"][0]
        assert document_edit["textDocument"] == {"uri": uri, "version": 1}
        assert document_edit["edits"] == [
            {"range": fix["range"], "newText": fix["replacement"]}
        ]

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 0, "character": 1},
                    },
                    "context": {
                        "diagnostics": [diagnostic],
                        "only": ["quickfix"],
                    },
                },
            }
        )
        assert session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ] == []

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": corrected_source}],
                },
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": diagnostic["range"],
                    "context": {
                        "diagnostics": [diagnostic],
                        "only": ["quickfix"],
                    },
                },
            }
        )
        assert session.receive_until(lambda message: message.get("id") == 4)[
            "result"
        ] == []
    finally:
        session.close()


def test_advisory_diagnostics_and_actions(executable, root):
    warning_source = (
        "int main() {\n"
        "  mut int value = 1;\n"
        "  return value;\n"
        "  int unreachable = 2;\n"
        "}\n"
    )
    ignored_source = (
        "int calculate() { return 1; }\n"
        "namespace output {\n"
        "  int write(int value) { return value; }\n"
        "}\n"
        "int main() { /* 🙂 */ (output::write(calculate())); return 0; }\n"
    )
    corrected_ignored_source = ignored_source.replace(
        "(output::write(calculate()));",
        "[[discard]] (output::write(calculate()));",
    )
    path = root / "advisory-diagnostics.gti"
    path.write_text(warning_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "workspace": {
                            "workspaceEdit": {"documentChanges": True}
                        },
                        "textDocument": {
                            "publishDiagnostics": {
                                "dataSupport": True,
                                "tagSupport": {"valueSet": [1, 2]},
                            },
                            "codeAction": {
                                "isPreferredSupport": True,
                                "codeActionLiteralSupport": {
                                    "codeActionKind": {
                                        "valueSet": ["quickfix"]
                                    }
                                },
                            },
                        },
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        publication = open_document(
            session, uri, warning_source, expect_clean=False, version=1
        )["params"]
        by_code = {
            diagnostic["code"]: diagnostic
            for diagnostic in publication["diagnostics"]
        }
        assert set(by_code) == {"GTI-S2095", "GTI-S2096"}, by_code
        for code, group in (
            ("GTI-S2095", "unreachable-code"),
            ("GTI-S2096", "unused-mut"),
        ):
            assert by_code[code]["severity"] == 2
            assert by_code[code]["tags"] == [1]
            assert by_code[code]["data"]["group"] == group
        unnecessary = by_code["GTI-S2096"]

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": unnecessary["range"],
                    "context": {
                        "diagnostics": [unnecessary],
                        "only": ["quickfix"],
                    },
                },
            }
        )
        actions = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert len(actions) == 1, actions
        assert actions[0]["isPreferred"] is False
        assert actions[0]["edit"]["documentChanges"][0]["edits"][0][
            "newText"
        ] == ""

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": ignored_source}],
                },
            }
        )
        ignored_publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"].get("uri") == uri
            and message["params"].get("version") == 2
            and any(
                diagnostic.get("code") == "GTI-S2009"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        ignored = next(
            diagnostic
            for diagnostic in ignored_publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2009"
        )
        assert ignored["data"]["group"] == "unused-result"
        assert ignored["message"].endswith(" (fix available)"), ignored
        expression_start = ignored_source.index("(output::write")
        assert ignored["data"]["fixes"][0]["range"] == {
            "start": lsp_position(ignored_source, expression_start),
            "end": lsp_position(ignored_source, expression_start),
        }, ignored

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": ignored["range"],
                    "context": {
                        "diagnostics": [ignored],
                        "only": ["quickfix"],
                    },
                },
            }
        )
        ignored_actions = session.receive_until(
            lambda message: message.get("id") == 3
        )["result"]
        assert len(ignored_actions) == 1, ignored_actions
        assert ignored_actions[0]["isPreferred"] is False
        assert ignored_actions[0]["diagnostics"] == [ignored]
        assert ignored_actions[0]["edit"]["documentChanges"][0]["textDocument"] == {
            "uri": uri,
            "version": 2,
        }
        assert ignored_actions[0]["edit"]["documentChanges"][0]["edits"][0][
            "newText"
        ] == "[[discard]] "
        assert ignored_actions[0]["edit"]["documentChanges"][0]["edits"][0][
            "range"
        ] == ignored["data"]["fixes"][0]["range"]
        edit = ignored_actions[0]["edit"]["documentChanges"][0]["edits"][0]
        applied_source = (
            ignored_source[:expression_start]
            + edit["newText"]
            + ignored_source[expression_start:]
        )
        assert applied_source == corrected_ignored_source

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": applied_source}],
                },
            }
        )
        corrected = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"].get("uri") == uri
            and message["params"].get("version") == 3
        )["params"]
        assert not has_error_diagnostics(corrected), corrected

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 30,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": ignored["range"],
                    "context": {"diagnostics": [ignored], "only": ["quickfix"]},
                },
            }
        )
        assert session.receive_until(lambda message: message.get("id") == 30)[
            "result"
        ] == []

        constructor_source = (
            "class Touch {\n"
            "public:\n"
            "  Touch(int& source) {}\n"
            "};\n"
            "int main() {\n"
            "  /* 😀 */ mut int source = 1;\n"
            "  Touch use{source};\n"
            "  return source;\n"
            "}\n"
        )
        for version, source in (
            (4, constructor_source),
            (
                5,
                constructor_source.replace(
                    "Touch(int& source) {}",
                    "Touch(mut int& source) { source += 1; }",
                ),
            ),
        ):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didChange",
                    "params": {
                        "textDocument": {"uri": uri, "version": version},
                        "contentChanges": [{"text": source}],
                    },
                }
            )
            current = session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
                and message["params"].get("uri") == uri
                and message["params"].get("version") == version
            )["params"]["diagnostics"]
            if version == 4:
                assert len(current) == 1, current
                old_constructor_warning = current[0]
                assert old_constructor_warning["code"] == "GTI-S2096"
                assert old_constructor_warning["range"] == {
                    "start": {"line": 5, "character": 11},
                    "end": {"line": 5, "character": 14},
                }, old_constructor_warning
            else:
                assert current == [], current

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": old_constructor_warning["range"],
                    "context": {
                        "diagnostics": [old_constructor_warning],
                        "only": ["quickfix"],
                    },
                },
            }
        )
        stale_actions = session.receive_until(
            lambda message: message.get("id") == 4
        )["result"]
        assert stale_actions == [], stale_actions
    finally:
        session.close()

    plain_session = LspSession(executable)
    try:
        plain_session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True}
                        }
                    }
                },
            }
        )
        plain_session.receive_until(lambda message: message.get("id") == 1)
        plain_session.send(
            {"jsonrpc": "2.0", "method": "initialized", "params": {}}
        )
        publication = open_document(
            plain_session, uri, warning_source, expect_clean=False, version=1
        )["params"]
        assert publication["diagnostics"]
        assert all("tags" not in item for item in publication["diagnostics"])
        assert all(
            not item["message"].endswith(" (fix available)")
            for item in publication["diagnostics"]
        )
    finally:
        plain_session.close()


def test_missing_standard_library_include_code_action(
    executable, root, symbol="vector", argument="int", header="std/vector",
    source=None,
):
    suffix = f"<{argument}>" if argument is not None else ""
    if source is None:
        source = f"// 🙂\nusing values = std::{symbol}{suffix};\n"
    include = f"import {header.replace(chr(47), chr(46))};\n"
    corrected_source = include + source
    path = root / "missing-standard-include.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "workspace": {
                            "workspaceEdit": {"documentChanges": True}
                        },
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True},
                            "codeAction": {
                                "isPreferredSupport": True,
                                "codeActionLiteralSupport": {
                                    "codeActionKind": {
                                        "valueSet": ["quickfix"]
                                    }
                                },
                            },
                        },
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and any(
                item.get("code") == "GTI-S2089"
                for item in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2089"
        )
        vector = source.index(symbol)
        assert diagnostic["range"] == {
            "start": lsp_position(source, vector),
            "end": lsp_position(source, vector + len(symbol)),
        }, diagnostic
        assert diagnostic["data"]["phase"] == "semantics", diagnostic
        assert diagnostic["data"]["fixes"] == [
            {
                "uri": uri,
                "range": {
                    "start": {"line": 0, "character": 0},
                    "end": {"line": 0, "character": 0},
                },
                "replacement": include,
                "message": f"Add import {header.replace(chr(47), chr(46))};",
                "repairId": "singleton:0",
                "applicability": "requiresReview",
            }
        ], diagnostic

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": diagnostic["range"],
                    "context": {
                        "diagnostics": [diagnostic],
                        "only": ["quickfix"],
                    },
                },
            }
        )
        actions = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert len(actions) == 1, actions
        action = actions[0]
        assert action["title"] == f"Add import {header.replace(chr(47), chr(46))};", action
        assert action["kind"] == "quickfix", action
        assert action["isPreferred"] is False, action
        assert action["edit"]["documentChanges"] == [
            {
                "textDocument": {"uri": uri, "version": 1},
                "edits": [
                    {
                        "range": {
                            "start": {"line": 0, "character": 0},
                            "end": {"line": 0, "character": 0},
                        },
                        "newText": include,
                    }
                ],
            }
        ], action

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": corrected_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_diagnostic_capability_negotiation(executable, root):
    source = (
        "int duplicate = 1;\n"
        "int duplicate = 2;\n"
        'int main() { string text = "value"; return 0; }\n'
    )
    path = root / "diagnostic-capabilities.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        assert "codeActionProvider" not in initialization["capabilities"]
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and bool(message["params"]["diagnostics"])
        )["params"]
        duplicate = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2006"
        )
        legacy_string = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2033"
        )
        assert "relatedInformation" not in duplicate
        assert "data" not in legacy_string
        assert "choose 'std::string' for owning text" in legacy_string["message"]
        assert "help: Use 'import std.string;'" in legacy_string["message"]
    finally:
        session.close()


def test_current_language_diagnostics(executable, root):
    source = (
        "class Cleanup { public: Cleanup() {} ~Cleanup() {} };\n"
        # Hosted programs admit owning namespace globals; constexpr program
        # storage still cannot retain runtime ownership.
        "Cleanup accepted_cleanup{};\n"
        "constexpr Cleanup global_cleanup{};\n"
        "int32_t runtime_value() { return 1; }\n"
        "constexpr int32_t called = runtime_value();\n"
        'int main(int bad) { string text = "value"; return bad; }\n'
    )
    path = root / "current-language-diagnostics.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            },
                            "codeAction": {
                                "codeActionLiteralSupport": {
                                    "codeActionKind": {
                                        "valueSet": ["quickfix"]
                                    }
                                }
                            },
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        assert initialization["capabilities"]["codeActionProvider"] == {
            "codeActionKinds": ["quickfix"],
            "resolveProvider": False,
        }
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and bool(message["params"]["diagnostics"])
        )["params"]
        constexpr_diagnostic = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2057"
            and "runtime_value" in diagnostic["message"]
        )
        assert constexpr_diagnostic["data"]["phase"] == "semantics"
        assert constexpr_diagnostic["data"]["hints"]
        assert constexpr_diagnostic["relatedInformation"][0]["location"][
            "uri"
        ] == uri
        constexpr_start = source.index("constexpr int32_t")
        accepted_line = source[: source.index("accepted_cleanup")].count("\n")
        assert not [
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic["range"]["start"]["line"] == accepted_line
        ], publication["diagnostics"]
        assert constexpr_diagnostic["relatedInformation"][0]["location"][
            "range"
        ]["start"] == lsp_position(source, constexpr_start)

        legacy_string = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2033"
        )
        assert legacy_string["data"]["phase"] == "semantics"
        assert "fixes" not in legacy_string["data"]
        assert legacy_string["data"]["hints"] == [
            "Use 'import std.string;' before naming 'std::string'.",
            "'std::string_view' is available from the standard prelude.",
        ]

        entry_diagnostic = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2032"
        )
        assert entry_diagnostic["data"]["phase"] == "semantics"
        assert "std::vector<std::string>" in entry_diagnostic["message"]
        assert entry_diagnostic["data"]["hints"]
        parameter_start = source.index("int bad")
        assert entry_diagnostic["range"] == {
            "start": lsp_position(source, parameter_start),
            "end": lsp_position(source, parameter_start + 3),
        }

        lifecycle = next(
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2061"
        )
        assert "constexpr program storage" in lifecycle["message"], lifecycle
        lifecycle_name = source.index("global_cleanup")
        assert lifecycle["range"] == {
            "start": lsp_position(source, lifecycle_name),
            "end": lsp_position(
                source, lifecycle_name + len("global_cleanup")
            ),
        }, lifecycle
        assert lifecycle["data"]["phase"] == "semantics", lifecycle
        assert lifecycle["data"]["hints"], lifecycle
        assert lifecycle["relatedInformation"], lifecycle
        destructor = source.index("~Cleanup")
        assert lifecycle["relatedInformation"][0]["location"]["range"] == {
            "start": lsp_position(source, destructor),
            "end": lsp_position(source, destructor + 1),
        }, lifecycle
        assert "fixes" not in lifecycle["data"], lifecycle
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/codeAction",
                "params": {
                    "textDocument": {"uri": uri},
                    "range": legacy_string["range"],
                    "context": {
                        "diagnostics": [legacy_string],
                        "only": ["quickfix"],
                    },
                },
            }
        )
        actions = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert actions == [], actions
    finally:
        session.close()


def test_recursive_layout_diagnostic(executable, root):
    source = (
        "struct Cell {\n"
        "  int value;\n"
        "  Cell inner;\n"
        "public:\n"
        "  Cell(int value, Cell cell) : value(value), inner(cell) {}\n"
        "};\n"
    )
    path = root / "recursive-layout.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "dataSupport": True,
                                "relatedInformation": True,
                            }
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and any(
                diagnostic.get("code") == "GTI-S2082"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2082"
        )
        field = source.index("Cell inner")
        assert diagnostic["range"] == {
            "start": lsp_position(source, field),
            "end": lsp_position(source, field + len("Cell")),
        }, diagnostic
        assert diagnostic["relatedInformation"], diagnostic
        assert "std::unique_ptr<Cell>" in diagnostic["data"]["hints"][0]
        inline = "struct Cell { expected<Cell, int> inner; };\n"
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 2},
                       "contentChanges": [{"text": inline}]},
        })
        changed = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and any(item.get("code") == "GTI-S2082"
                    for item in message["params"]["diagnostics"])
        )["params"]
        cycle = next(item for item in changed["diagnostics"]
                     if item.get("code") == "GTI-S2082")
        start = inline.index("expected")
        assert cycle["range"] == {
            "start": lsp_position(inline, start),
            "end": lsp_position(inline, start + len("expected")),
        }, cycle
        assert cycle["relatedInformation"], cycle
        assert "std::unique_ptr<Cell>" in cycle["data"]["hints"][0]
        assert not cycle.get("data", {}).get("fixes"), cycle
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 3},
                       "contentChanges": [{"text": "struct Cell { expected<int, int> inner; };\n"}]},
        })
        cleared = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]
        assert not has_error_diagnostics(cleared), cleared
    finally:
        session.close()


def test_expected_propagation_tooling(executable, root):
    source = (
        "expected<int, int> leaf(int value) { return value; }\n"
        "expected<int, int> forward(expected<int, int> result) {\n"
        "  return    ? result;\n"
        "}\n"
        "int invalid() { return ?1; }\n"
    )
    path = root / "expected-propagation-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and any(
                diagnostic.get("code") == "GTI-S2086"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2086"
        )
        invalid_operator = source.index("?1")
        assert diagnostic["range"] == {
            "start": lsp_position(source, invalid_operator),
            "end": lsp_position(source, invalid_operator + 1),
        }, diagnostic

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        edits = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert edits and "return ?result;" in edits[0]["newText"], edits
    finally:
        session.close()


def test_static_assertion_tooling(executable, root):
    source = (
        "int main() {\n"
        "  constexpr bool ready = false;\n"
        '  static_assert(ready, "ready must be true");\n'
        "  return 0;\n"
        "}\n"
    )
    path = root / "static-assertion-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "documentSymbol": {
                                "hierarchicalDocumentSymbolSupport": True
                            },
                            "publishDiagnostics": {"dataSupport": True},
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        keyword_type = token_types.index("keyword")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and bool(message["params"]["diagnostics"])
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2079"
        )
        assertion_use = source.index("ready", source.index("static_assert"))
        assert diagnostic["range"] == {
            "start": lsp_position(source, assertion_use),
            "end": lsp_position(source, assertion_use + len("ready")),
        }, diagnostic
        assert diagnostic["data"] == {"phase": "semantics"}, diagnostic
        assert "ready must be true" in diagnostic["message"], diagnostic

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        token_data = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(token_data)
        assertion_keyword = source.index("static_assert")
        keyword_position = lsp_position(source, assertion_keyword)
        keyword_token = tokens[
            (keyword_position["line"], keyword_position["character"])
        ]
        assert keyword_token["type"] == keyword_type, keyword_token
        assert keyword_token["length"] == len("static_assert"), keyword_token

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, assertion_use + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert hover and "```gti\nbool\n```" in hover["contents"]["value"], hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/documentSymbol",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        outline = session.receive_until(lambda message: message.get("id") == 4)[
            "result"
        ]
        assert [symbol["name"] for symbol in outline] == ["main"], outline

        valid_source = source.replace("false", "true")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        cleared = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        assert cleared["diagnostics"] == [], cleared
    finally:
        session.close()


def test_function_contract_diagnostics(executable, root):
    source = "[[noreturn]] void stop() { /* 😀 */ return; }\nint main() { return 0; }\n"
    path = root / "function-contract.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send({
            "jsonrpc": "2.0", "id": 1, "method": "initialize",
            "params": {"capabilities": {"textDocument": {
                "publishDiagnostics": {"dataSupport": True}
            }}},
        })
        initialized = session.receive_until(lambda message: message.get("id") == 1)
        token_types = initialized["result"]["capabilities"]["semanticTokensProvider"]["legend"]["tokenTypes"]
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didOpen",
            "params": {"textDocument": {"uri": uri, "languageId": "gti",
                                         "version": 1, "text": source}},
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )["params"]
        diagnostic = next(item for item in publication["diagnostics"]
                          if item.get("code") == "GTI-S2099")
        start = source.index("return;")
        assert diagnostic["range"] == {
            "start": lsp_position(source, start),
            "end": lsp_position(source, start + len("return")),
        }, diagnostic
        assert diagnostic["data"]["phase"] == "semantics", diagnostic
        assert "cannot return normally" in diagnostic["message"], diagnostic
        assert not diagnostic["data"].get("fixes"), diagnostic
        corrected = source.replace("return;", "while (true) {}")
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 2},
                       "contentChanges": [{"text": corrected}]},
        })
        cleared = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        assert not has_error_diagnostics(cleared), cleared

        incomplete = "/* 😀 */ [[track_caller] void broken() {}\nint main() { return 0; }\n"
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 3},
                       "contentChanges": [{"text": incomplete}]},
        })
        broken = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]
        malformed = next(item for item in broken["diagnostics"]
                         if item.get("code") == "GTI-P0001")
        unexpected = incomplete.index("void")
        assert malformed["range"] == {
            "start": lsp_position(incomplete, unexpected),
            "end": lsp_position(incomplete, unexpected + len("void")),
        }, malformed
        assert malformed["data"]["phase"] == "parsing", malformed
        assert "after declaration attributes" in malformed["message"], malformed
        fixes = malformed["data"]["fixes"]
        assert len(fixes) == 1, fixes
        fix = fixes[0]
        assert fix["replacement"] == "]" and fix["uri"] == uri, fix
        assert fix["range"] == {
            "start": lsp_position(incomplete, unexpected),
            "end": lsp_position(incomplete, unexpected),
        }, fix

        repaired = incomplete[:unexpected] + fix["replacement"] + incomplete[unexpected:]
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 4},
                       "contentChanges": [{"text": repaired}]},
        })
        repaired_publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
        )["params"]
        assert not has_error_diagnostics(repaired_publication), repaired_publication
        invalid_test = "/* 😀 */ [[test]] int invalid_test() { return 0; }\n"
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 5},
                       "contentChanges": [{"text": invalid_test}]},
        })
        test_publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 5
        )["params"]
        test_diagnostic = next(item for item in test_publication["diagnostics"]
                               if item.get("code") == "GTI-S2099")
        attribute_start = invalid_test.index("test]]")
        assert test_diagnostic["range"] == {
            "start": lsp_position(invalid_test, attribute_start),
            "end": lsp_position(invalid_test, attribute_start + 4),
        }, test_diagnostic
        assert "void" in test_diagnostic["message"] and "test" in test_diagnostic["message"]
        assert not test_diagnostic["data"].get("fixes"), test_diagnostic
        valid_test = "[[test]] void valid_test() {}\n"
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 6},
                       "contentChanges": [{"text": valid_test}]},
        })
        test_corrected = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 6
        )["params"]
        assert not has_error_diagnostics(test_corrected), test_corrected
        session.send({
            "jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
            "params": {"textDocument": {"uri": uri},
                       "position": lsp_position(valid_test, valid_test.index("valid_test"))},
        })
        hover = session.receive_until(lambda message: message.get("id") == 2)
        assert "[[test]]" in json.dumps(hover), hover
        annotated = "[[cold, inline]] int hinted() { return 7; }\n[[noinline]] int main() { return hinted() - 7; }\n"
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 7},
                       "contentChanges": [{"text": annotated}]},
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 7
        )["params"]
        assert not has_error_diagnostics(publication), publication
        session.send({
            "jsonrpc": "2.0", "id": 3, "method": "textDocument/semanticTokens/full",
            "params": {"textDocument": {"uri": uri}},
        })
        tokens = semantic_tokens_by_position(session.receive_until(
            lambda message: message.get("id") == 3)["result"]["data"])
        for attribute in ("cold", "inline", "noinline"):
            position = lsp_position(annotated, annotated.index(attribute))
            token = tokens[(position["line"], position["character"])]
            assert token["type"] == token_types.index("decorator"), (attribute, token)
        conflicting = annotated.replace("cold, inline", "inline, noinline")
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 8},
                       "contentChanges": [{"text": conflicting}]},
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 8
        )["params"]
        conflict = next(item for item in publication["diagnostics"] if item.get("code") == "GTI-S2099")
        position = conflicting.index("noinline")
        assert conflict["range"] == {
            "start": lsp_position(conflicting, position),
            "end": lsp_position(conflicting, position + len("noinline")),
        }, conflict
        assert "cannot be combined" in conflict["message"], conflict
        assert not conflict["data"].get("fixes"), conflict

        lifecycle = "struct S { [[inline]] S() {} [[cold, noinline]] ~S() {} };\nint main() { S value{}; return 0; }\n"
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 9},
                       "contentChanges": [{"text": lifecycle}]},
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 9
        )["params"]
        assert not has_error_diagnostics(publication), publication
        for request_id, offset, expected in (
            (4, lifecycle.index("S()"), "[[inline]]"),
            (5, lifecycle.index("~S()") + 1, "[[noinline]]"),
        ):
            session.send({
                "jsonrpc": "2.0", "id": request_id, "method": "textDocument/hover",
                "params": {"textDocument": {"uri": uri},
                           "position": lsp_position(lifecycle, offset)},
            })
            hover = session.receive_until(lambda message: message.get("id") == request_id)
            assert expected in json.dumps(hover), hover

        invalid_lifecycle = lifecycle.replace("[[inline]]", "[[inline, noinline]]")
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 10},
                       "contentChanges": [{"text": invalid_lifecycle}]},
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 10
        )["params"]
        conflict = next(item for item in publication["diagnostics"] if item.get("code") == "GTI-S2099")
        offset = invalid_lifecycle.index("noinline")
        assert conflict["range"] == {
            "start": lsp_position(invalid_lifecycle, offset),
            "end": lsp_position(invalid_lifecycle, offset + len("noinline")),
        }, conflict
        assert "cannot be combined" in conflict["message"], conflict
        assert not conflict["data"].get("fixes"), conflict

    finally:
        session.close()


def test_constraint_failure_provenance(executable, root):
    contract = (
        (
            'export module constraint_contract;\n'
            'namespace library {\n'
            'export concept snapshot_as<R, T> = requires(T& value) { { value.snapshot() } -> R; };\n'
            'export concept readable<T> = snapshot_as<int, T>;\n'
            'export int read<A, B>(A& unrelated, B& value) requires readable<B> { return value.snapshot(); }\n'
            '}\n'
        )
    )
    library_path = root / "constraint-contract.gti"
    library_path.write_text(contract, encoding="utf-8")
    source = (
        'import "constraint-contract.gti";\n'
        "struct Item { public: Item() = default; };\n"
        "int main() { Item first{}; Item target{}; "
        "return library::read(first, /* 😀 */ target); }\n"
    )
    path = root / "constraint-provenance.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send({
            "jsonrpc": "2.0", "id": 1, "method": "initialize",
            "params": {"capabilities": {"textDocument": {
                "publishDiagnostics": {"relatedInformation": True,
                                       "dataSupport": True}
            }}},
        })
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didOpen",
            "params": {"textDocument": {"uri": uri, "languageId": "gti",
                                         "version": 1, "text": source}},
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )["params"]
        diagnostic = next(item for item in publication["diagnostics"]
                          if item.get("code") == "GTI-S2029")
        assert "Argument 2 has type 'Item'" in diagnostic["message"], diagnostic
        assert "library::readable<Item>" in diagnostic["message"], diagnostic
        target = source.index("target);")
        assert diagnostic["range"] == {
            "start": lsp_position(source, target),
            "end": lsp_position(source, target + len("target")),
        }, diagnostic
        assert diagnostic["data"]["phase"] == "semantics", diagnostic
        assert diagnostic["data"]["hints"], diagnostic
        assert not diagnostic["data"].get("fixes"), diagnostic
        related = diagnostic["relatedInformation"]
        assert any("has no member 'snapshot()'" in item["message"]
                   and item["location"]["uri"] == library_path.resolve().as_uri()
                   for item in related), diagnostic
        assert any("library::snapshot_as<int32_t, Item>" in item["message"]
                   for item in related), diagnostic

        # The same source contract now finds a member but rejects its result.
        wrong_result = source.replace(
            "struct Item { public: Item() = default; };", "struct Item { bool snapshot() { return true; }  public: Item() = default; };")
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 2},
                       "contentChanges": [{"text": wrong_result}]},
        })
        changed = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        mismatch = next(item for item in changed["diagnostics"]
                        if item.get("code") == "GTI-S2029")
        assert any("returns 'bool'" in item["message"]
                   and item["location"]["uri"] == uri
                   for item in mismatch["relatedInformation"]), mismatch

        valid = source.replace(
            "struct Item { public: Item() = default; };", "struct Item { int snapshot() { return 7; }  public: Item() = default; };")
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": uri, "version": 3},
                       "contentChanges": [{"text": valid}]},
        })
        cleared = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]
        assert not has_error_diagnostics(cleared), cleared
    finally:
        session.close()


def test_concrete_generic_diagnostics(executable, root):
    source = (
        "class Bound<T, uint64_t N> {\n"
        '  static_assert(N <= uint64_t(4), "capacity too large");\n'
        " public: Bound() = default; };\n"
        "int main() {\n"
        "  Bound<int32_t, 5> value{};\n"
        "  return 0;\n"
        "}\n"
    )
    path = root / "concrete-generic-diagnostics.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            }
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and any(
                diagnostic.get("code") == "GTI-S2079"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2079"
        )
        assert diagnostic["data"] == {"phase": "semantics"}, diagnostic
        assert "capacity too large" in diagnostic["message"], diagnostic
        related_messages = {
            related["message"] for related in diagnostic["relatedInformation"]
        }
        assert "Concrete substitution: 'T' = 'int32_t'." in related_messages
        assert "Concrete substitution: 'N' = '5'." in related_messages
        assert "Concrete generic instance requested here." in related_messages

        valid_source = source.replace("Bound<int32_t, 5>", "Bound<int32_t, 4>")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        cleared = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        assert cleared["diagnostics"] == [], cleared
    finally:
        session.close()


def test_constructor_ownership_diagnostic(executable, root):
    source = (
        "import std.string;\n"
        "class Path {\n"
        "public:\n"
        "  Path(std::string value) {}\n"
        " public: Path() = default; };\n"
        "int main() {\n"
        '  mut std::string source = std::string("/hello/world.txt");\n'
        "  Path parsed = Path(source);\n"
        "  return 0;\n"
        "}\n"
    )
    path = root / "constructor-ownership-diagnostic.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            }
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and any(
                diagnostic.get("code") == "GTI-S2018"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2018"
        )
        argument = source.rfind("source);")
        declaration = source.index("Path(std::string")
        assert (
            "Constructor argument 1 would call the deleted copy constructor "
            "of 'std::string'" in diagnostic["message"]
        )
        assert diagnostic["range"] == {
            "start": lsp_position(source, argument),
            "end": lsp_position(source, argument + len("source")),
        }
        assert diagnostic["data"]["phase"] == "semantics"
        assert diagnostic["data"]["hints"] == [
            "Pass the argument with std::move(...) when this call should "
            "transfer ownership."
        ]
        assert "fixes" not in diagnostic["data"]
        assert not any(
            item.get("code") == "GTI-S2012"
            for item in publication["diagnostics"]
        )
        assert len(diagnostic["relatedInformation"]) == 1
        related = diagnostic["relatedInformation"][0]
        assert related["location"]["uri"] == uri
        assert related["location"]["range"] == {
            "start": lsp_position(source, declaration),
            "end": lsp_position(source, declaration + len("Path")),
        }
        assert related["message"] == "Exact-type candidate: Path(std::string)"
    finally:
        session.close()


def test_expected_success_ownership_diagnostic(executable, root):
    source = (
        'import std.string;\n'
        'enum class error { failed };\n'
        'std::string relay(std::string word) { return word; }\n'
        'expected<std::string, error> value() {\n'
        '  std::string text = std::string("tea");\n'
        '  /*😀*/ return text;\n'
        '}\n'
        'int main() { return 0; }\n'
    )
    path = root / "expected-success-ownership.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)

    def publication(version):
        return session.receive_until(lambda message:
            message.get("method") == "textDocument/publishDiagnostics"
            and message["params"].get("uri") == uri
            and message["params"].get("version") == version)["params"]["diagnostics"]

    try:
        session.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                      "params": {"capabilities": {"textDocument": {
                          "publishDiagnostics": {"dataSupport": True}}}}})
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
                      "params": {"textDocument": {"uri": uri, "languageId": "gti",
                                                  "version": 1, "text": source}}})
        errors = publication(1)
        # The result's implicit constructor would copy the named owner. That
        # is the return's own copy: no constructor call is written, so it is
        # not reported as a constructor argument.
        assert [item.get("code") for item in errors] == ["GTI-S2003"], errors
        diagnostic = errors[0]
        offset = source.index("return text") + len("return ")
        assert diagnostic["range"] == {
            "start": lsp_position(source, offset),
            "end": lsp_position(source, offset + 4)}, diagnostic
        assert diagnostic["message"].startswith(
            "Cannot return 'text' by copy because type 'std::string' is "
            "move-only."), diagnostic
        assert diagnostic["data"]["hints"] == [
            "Use 'return std::move(text);' to transfer ownership."]
        assert "fixes" not in diagnostic["data"]
        session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                      "params": {"textDocument": {"uri": uri, "version": 2},
                                 "contentChanges": [{"text": source.replace(
                                     "return text;", "return std::move(text);")}]}})
        assert (publication(2) == [])
    finally:
        session.close()


def test_read_only_receiver_diagnostic(executable, root):
    source = (
        "struct Component {\n"
        "  mut int offset = 0;\n"
        " public: Component() = default; };\n"
        "class Path {\n"
        "public:\n"
        "  void update() { component.offset = 1; }\n"
        "private:\n"
        "  mut Component component = Component();\n"
        " public: Path() = default; };\n"
    )
    path = root / "read-only-receiver-diagnostic.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            }
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and any(
                diagnostic.get("code") == "GTI-S2002"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item
            for item in publication["diagnostics"]
            if item.get("code") == "GTI-S2002"
        )
        written_field = source.index("offset = 1")
        method = source.index("update()")
        root_field = source.index("component = Component")
        assert diagnostic["message"].splitlines()[0] == (
            "Cannot modify field 'offset' because method 'update' has no "
            "trailing 'mut' receiver qualifier."
        ), diagnostic
        assert diagnostic["range"] == {
            "start": lsp_position(source, written_field),
            "end": lsp_position(source, written_field + len("offset")),
        }
        assert diagnostic["data"] == {
            "phase": "semantics",
            "hints": [
                "Add trailing 'mut' only if callers should require a mutable "
                "'Path'; otherwise avoid changing receiver state in this method."
            ],
        }
        assert "fixes" not in diagnostic["data"]
        assert not any(
            item.get("code") == "GTI-S2000"
            for item in publication["diagnostics"]
        )
        assert len(diagnostic["relatedInformation"]) == 2
        method_related, field_related = diagnostic["relatedInformation"]
        assert method_related["location"] == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, method),
                "end": lsp_position(source, method + len("update")),
            },
        }
        assert method_related["message"] == "Method 'update' is read-only by default."
        assert field_related["location"] == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, root_field),
                "end": lsp_position(source, root_field + len("component")),
            },
        }
        assert field_related["message"] == (
            "Field 'component' is declared mutable, but it is writable only "
            "through a mutable receiver."
        )

        valid_source = source.replace("void update()", "void update() mut")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        cleared = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        assert cleared["diagnostics"] == [], cleared
    finally:
        session.close()


def test_global_borrow_return_diagnostics(executable, root):
    valid_source = (
        "class Application { public: "
        "static mut Application& Get() { "
        "unsafe { return *Application::app; } } "
        "void Update() mut {} private: "
        "static mut Application* app = nullptr;  public: Application() = default; };\n"
        "void update() { Application::Get().Update(); }\n"
        "int main() { update(); return 0; }\n"
    )
    invalid_source = (
        "class Application { public: "
        "static mut Application& Get() { "
        "unsafe { return *Application::app; } } private: "
        "static mut Application* app = nullptr;  public: Application() = default; };\n"
        "int main() {\n"
        "  mut Application& first = Application::Get();\n"
        "  mut Application& second = Application::Get();\n"
        "  return 0;\n"
        "}\n"
    )
    path = root / "global-borrow-return.gti"
    path.write_text(valid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            }
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": valid_source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        if os.environ.get("GTI_NATIVE_BORROW_CHECK") == "1":
            # The unsafe block answers for what the pointer lends, as in Rust.
            assert publication["diagnostics"] == [], publication
        else:
            # RFC 0004: the persistent-storage effect check reports the second
            # exclusive access to the global through Get().
            conflicts = [
                diagnostic
                for diagnostic in publication["diagnostics"]
                if diagnostic.get("code") == "GTI-S2045"
                and "persistent storage through an overlapping path"
                in diagnostic.get("message", "")
            ]
            assert len(conflicts) == 1, publication
            assert len(publication["diagnostics"]) == 1, publication
            conflict = conflicts[0]
            second_call = invalid_source.rindex("Application::Get()") + len(
                "Application::Get("
            )
            assert conflict["range"]["start"] == lsp_position(
                invalid_source, second_call
            ), conflict
            assert conflict["data"]["phase"] == "semantics", conflict
            messages = [item["message"] for item in conflict["relatedInformation"]]
            assert "The protected borrow originates here." in messages, conflict
            assert any("conflicting transitive storage access" in message
                       for message in messages), conflict

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_unique_ptr_null_state_tooling(executable, root):
    valid_source = (
        "import std.memory;\n"
        "class Example { public: Example() {} };\n"
        "void consume(std::unique_ptr<Example> value) {}\n"
        "int main() {\n"
        "  mut std::unique_ptr<Example> value = nullptr;\n"
        "  value.reset();\n"
        "  value = nullptr;\n"
        "  return 0;\n"
        "}\n"
    )
    invalid_source = valid_source.replace(
        "  return 0;\n", "  consume(nullptr);\n  return 0;\n"
    )
    path = root / "unique-ptr-null-state.gti"
    path.write_text(valid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            }
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": valid_source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        mismatches = [
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2003"
            and "has type 'nullptr_t'" in diagnostic.get("message", "")
        ]
        assert len(mismatches) == 1, publication
        mismatch = mismatches[0]
        null_argument = invalid_source.rindex("nullptr")
        assert mismatch["range"] == {
            "start": lsp_position(invalid_source, null_argument),
            "end": lsp_position(invalid_source, null_argument + len("nullptr")),
        }, mismatch
        assert mismatch["data"]["phase"] == "semantics", mismatch
        assert mismatch["data"]["hints"], mismatch

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_cpp_reserved_identifier_diagnostic(executable, root):
    source = "int main() { int template = 1; return 0; }\n"
    path = root / "reserved-identifier.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True}
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        keyword_type = token_types.index("keyword")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and bool(message["params"]["diagnostics"])
        )["params"]
        assert len(publication["diagnostics"]) == 1, publication
        diagnostic = publication["diagnostics"][0]
        start = source.index("template")
        assert diagnostic["code"] == "GTI-P0002", diagnostic
        assert diagnostic["data"] == {"phase": "parsing"}, diagnostic
        assert diagnostic["message"] == (
            "'template' is a reserved C++ keyword and cannot be used as a GTI "
            "identifier."
        )
        assert diagnostic["range"] == {
            "start": lsp_position(source, start),
            "end": lsp_position(source, start + len("template")),
        }

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        token_data = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(token_data)
        position = lsp_position(source, start)
        token = tokens[(position["line"], position["character"])]
        assert token["type"] == keyword_type, token
        assert token["length"] == len("template"), token
    finally:
        session.close()


def test_contextual_signed_integer_diagnostic(executable, root):
    source = (
        "int main() {\n"
        "  uint8_t value = 5;\n"
        "  bool invalid = value == -1;\n"
        "  return 0;\n"
        "}\n"
    )
    path = root / "contextual-signed-integer.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )["params"]
        diagnostics = [
            diagnostic
            for diagnostic in publication["diagnostics"]
            if diagnostic.get("code") == "GTI-S2004"
        ]
        assert len(diagnostics) == 1, publication
        diagnostic = diagnostics[0]
        digit = source.rindex("-1") + 1
        assert "Integer literal '-1'" in diagnostic["message"], diagnostic
        assert diagnostic["data"]["phase"] == "semantics", diagnostic
        assert len(diagnostic["data"]["hints"]) == 1, diagnostic
        assert "fixes" not in diagnostic["data"], diagnostic
        assert diagnostic["range"] == {
            "start": lsp_position(source, digit),
            "end": lsp_position(source, digit + 1),
        }, diagnostic
        # The same compiler-owned rule applies to broad numeric constraints.
        # Changing only the concrete instance clears the range error; changing
        # the literal then admits the unsigned instance in a fresh generation.
        for version, literal, argument, rejected in (
            (2, "-1", "uint8_t(0)", True),
            (3, "-1", "-1.0d", False),
            (4, "0", "uint8_t(0)", False),
        ):
            updated = (
                "// numeric literal context 😀\n"
                f"bool equal<std::numeric T>(T value) {{ return value == ({literal}); }}\n"
                f"int main() {{ if (equal({argument})) {{ return 0; }} return 1; }}\n"
            )
            session.send({
                "jsonrpc": "2.0", "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": version},
                    "contentChanges": [{"text": updated}],
                },
            })
            changed = session.receive_until(
                lambda message: message.get("method") == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == version
            )["params"]
            errors = [item for item in changed["diagnostics"]
                      if item.get("severity", 1) == 1]
            if rejected:
                assert len(errors) == 1, changed
                assert errors[0]["code"] == "GTI-S2004", changed
                start = updated.index("(-1)") + 2
                assert errors[0]["range"] == {
                    "start": lsp_position(updated, start),
                    "end": lsp_position(updated, start + 1),
                }, changed
            else:
                assert not errors, changed
    finally:
        session.close()


def test_layout_query_tooling(executable, root):
    source = (
        "using Word = uint32_t;\n"
        "struct Record { uint8_t tag; uint64_t payload; };\n"
        "constexpr uint64_t record_size = sizeof(Record);\n"
        "static_assert(record_size == uint64_t(16));\n"
        "constexpr double precise = 0.1d;\n"
        "constexpr uint64_t word_size = sizeof (Word);\n"
        "constexpr uint64_t word_alignment = alignof(Word);\n"
        "int main() { return int32_t(word_size - word_alignment); }\n"
    )
    path = root / "layout-query-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        operator_type = token_types.index("operator")
        builtin_type = token_types.index("type")
        number_type = token_types.index("number")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        assert not has_error_diagnostics(publication["params"]), publication

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        token_data = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(token_data)
        double_position = lsp_position(source, source.index("double"))
        double_token = tokens[(double_position["line"],
                               double_position["character"])]
        assert double_token["type"] == builtin_type, double_token
        literal_position = lsp_position(source, source.index("0.1d"))
        literal_token = tokens[(literal_position["line"],
                                literal_position["character"])]
        assert literal_token["type"] == number_type, literal_token
        assert literal_token["length"] == len("0.1d"), literal_token
        for spelling in ("sizeof", "alignof"):
            position = lsp_position(source, source.index(spelling))
            token = tokens[(position["line"], position["character"])]
            assert token["type"] == operator_type, (spelling, token)
            assert token["length"] == len(spelling), (spelling, token)

        sizeof_offset = source.index("sizeof")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, sizeof_offset + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert hover and "uint64_t" in json.dumps(hover), hover

        queried_alias = source.index("Word", source.index("sizeof"))
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, queried_alias + 1),
                },
            }
        )
        definition = session.receive_until(lambda message: message.get("id") == 4)[
            "result"
        ]
        assert definition, definition
        assert definition["range"]["start"] == lsp_position(
            source, source.index("Word")
        ), definition

        precise_use = source.index("precise")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 50,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, precise_use + 1),
                },
            }
        )
        precise_hover = session.receive_until(
            lambda message: message.get("id") == 50
        )["result"]
        assert precise_hover and "double" in json.dumps(precise_hover), precise_hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        edits = session.receive_until(lambda message: message.get("id") == 5)[
            "result"
        ]
        assert edits and "sizeof(Word)" in edits[0]["newText"], edits

        invalid_source = (
            "class Record;\n"
            "uint64_t bad = sizeof(Record);\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        layout_diagnostic = next(
            diagnostic
            for diagnostic in invalid["diagnostics"]
            if diagnostic.get("code") == "GTI-S2063"
        )
        queried_record = invalid_source.rindex("Record")
        assert layout_diagnostic["range"] == {
            "start": lsp_position(invalid_source, queried_record),
            "end": lsp_position(invalid_source, queried_record + len("Record")),
        }, layout_diagnostic
        assert "fixes" not in layout_diagnostic.get("data", {}), layout_diagnostic

        incomplete_source = "uint64_t broken = sizeof(\nint intact = 1;\n"
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": incomplete_source}],
                },
            }
        )
        incomplete = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]
        assert any(
            diagnostic.get("code") == "GTI-P0001"
            for diagnostic in incomplete["diagnostics"]
        ), incomplete
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 6)
    finally:
        session.close()


def test_integer_arithmetic_tooling(executable, root):
    source = (
        "import std.numeric;\n"
        "int main() {\n"
        "  auto result = std::checked_add(int8_t(1), int8_t(2));\n"
        "  uint8_t wrapped = std::wrapping_add(uint8_t(255), uint8_t(1));\n"
        "  return int32_t(result.value_or(int8_t(0))) + int32_t(wrapped);\n"
        "}\n"
    )
    path = root / "checked-integer-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "completion": {
                                "completionItem": {"snippetSupport": True}
                            },
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        assert not has_error_diagnostics(publication["params"]), publication

        selected = source.index("checked_add")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, selected + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        rendered = json.dumps(hover)
        assert "checked_add" in rendered, hover
        assert "expected<int8_t, std::arithmetic_errc>" in rendered, hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, selected + 1),
                },
            }
        )
        definition = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert definition and definition["uri"].endswith("/std/numeric.gti"), definition

        wrapping = source.index("wrapping_add")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 30,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, wrapping + 1),
                },
            }
        )
        wrapping_hover = session.receive_until(
            lambda message: message.get("id") == 30
        )["result"]
        wrapping_rendered = json.dumps(wrapping_hover)
        assert "uint8_t std::wrapping_add" in wrapping_rendered, wrapping_hover
        assert "uint8_t left, uint8_t right" in wrapping_rendered, wrapping_hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 31,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, wrapping + 1),
                },
            }
        )
        wrapping_definition = session.receive_until(
            lambda message: message.get("id") == 31
        )["result"]
        assert wrapping_definition and wrapping_definition["uri"].endswith(
            "/std/numeric.gti"
        ), wrapping_definition

        completion_source = source.replace(
            "std::checked_add(int8_t(1), int8_t(2))", "std::checked_"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": completion_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )
        prefix = completion_source.index("std::checked_") + len("std::checked_")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(completion_source, prefix),
                },
            }
        )
        completion = session.receive_until(lambda message: message.get("id") == 4)[
            "result"
        ]
        labels = {item["label"] for item in completion["items"]}
        assert {"checked_add", "checked_sub", "checked_mul"} <= labels, completion
    finally:
        session.close()


def test_owned_move_capture_tooling(executable, root):
    source = (
        "import std.memory;\n"
        "class Owner { public: Owner() {} Owner(Owner& other) = delete; "
        "Owner(Owner&& other) = default; int read() { return 7; } };\n"
        "int main() { Owner source{}; "
        "auto action = [owned = std::move(source)]() -> int { "
        "return owned.read(); }; return action() - 7; }\n"
    )
    path = root / "owned-move-capture-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "publishDiagnostics": {"dataSupport": True},
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        variable_type = token_types.index("variable")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        assert not has_error_diagnostics(publication["params"]), publication

        capture_target = source.index("owned = std::move")
        capture_source = source.index("source)", capture_target)
        capture_body = source.index("owned.read")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, capture_body + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert hover and "```gti\\nOwner\\n```" in json.dumps(hover), hover
        assert "owned move capture" in json.dumps(hover), hover
        assert hover["range"] == {
            "start": lsp_position(source, capture_body),
            "end": lsp_position(source, capture_body + len("owned")),
        }, hover

        for request_id, query_offset, expected_offset, spelling in (
            (3, capture_source, source.index("source{}"), "source"),
            (4, capture_body, capture_target, "owned"),
        ):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/definition",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, query_offset + 1),
                    },
                }
            )
            definition = session.receive_until(
                lambda message, request_id=request_id: message.get("id")
                == request_id
            )["result"]
            assert definition and definition["uri"] == uri, definition
            assert definition["range"] == {
                "start": lsp_position(source, expected_offset),
                "end": lsp_position(source, expected_offset + len(spelling)),
            }, definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 5)[
                "result"
            ]["data"]
        )
        target_position = lsp_position(source, capture_target)
        source_position = lsp_position(source, capture_source)
        body_position = lsp_position(source, capture_body)
        assert tokens[
            (target_position["line"], target_position["character"])
        ]["type"] == variable_type
        assert tokens[
            (target_position["line"], target_position["character"])
        ]["modifiers"] & 4
        assert tokens[
            (source_position["line"], source_position["character"])
        ]["type"] == variable_type
        assert tokens[(body_position["line"], body_position["character"])][
            "type"
        ] == variable_type

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 4, "insertSpaces": True},
                },
            }
        )
        formatting = session.receive_until(lambda message: message.get("id") == 6)[
            "result"
        ]
        assert formatting and (
            "[owned = std::move(source)]() -> int {"
            in formatting[0]["newText"]
        ), formatting

        invalid_source = (
            "int main() { int source = 1; "
            "auto invalid = [owned = missing]() -> int { return owned; }; "
            "int recovered = 2; return recovered; }\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        init_diagnostic = next(
            diagnostic
            for diagnostic in invalid["diagnostics"]
            if diagnostic.get("code") == "GTI-S2001"
        )
        missing = invalid_source.index("missing")
        assert init_diagnostic["range"] == {
            "start": lsp_position(invalid_source, missing),
            "end": lsp_position(invalid_source, missing + len("missing")),
        }, init_diagnostic
    finally:
        session.close()


def test_native_record_tooling(executable, root):
    source = (
        "[[c_opaque]] struct NativeHandle;\n"
        "[[c_abi]]\n"
        "struct NativePoint {\n"
        "  mut float x;\n"
        "  mut float y;\n"
        "};\n"
        "[[c_abi]] struct NativeBytes { mut uint8_t bytes[4]; };\n"
        "[[c_abi]] union NativePayload { mut uint64_t bits; mut double real; };\n"
        "extern \"C\" { NativeHandle* native_open(); "
        "void native_close(NativeHandle* handle); "
        "NativePoint point_roundtrip(NativePoint value); "
        "c_string native_name(); "
        "int32_t native_length(c_string value); "
        '[[c_array(count)]] [[link_name("gti_native_handles")]] '
        "NativeHandle** handles(int32_t* count); }\n"
        "int main() { return native_length(\"gti\") - 3 + "
        "int32_t(sizeof(NativePoint) - uint64_t(8)); }\n"
    )
    path = root / "native-record-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {
                                "contentFormat": ["markdown", "plaintext"]
                            },
                            "publishDiagnostics": {"dataSupport": True},
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        attribute_type = token_types.index("decorator")
        parameter_type = token_types.index("parameter")
        struct_type = token_types.index("struct")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        assert not has_error_diagnostics(publication["params"]), publication

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(
                        source, source.index("NativePoint") + 1
                    ),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert hover and "[[c_abi]]" in json.dumps(hover), hover
        assert "size 8 bytes" in json.dumps(hover), hover
        assert "ABI alignment 4 bytes" in json.dumps(hover), hover

        session.send({"jsonrpc": "2.0", "id": 200, "method": "textDocument/hover",
                      "params": {"textDocument": {"uri": uri},
                                 "position": lsp_position(source, source.index("NativePayload") + 1)}})
        union_hover = session.receive_until(lambda message: message.get("id") == 200)["result"]
        assert "union NativePayload" in json.dumps(union_hover), union_hover
        assert "size 8 bytes" in json.dumps(union_hover), union_hover
        assert "ABI alignment 8 bytes" in json.dumps(union_hover), union_hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 20,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(
                        source, source.index("NativeHandle") + 1
                    ),
                },
            }
        )
        opaque_hover = session.receive_until(
            lambda message: message.get("id") == 20
        )["result"]
        assert opaque_hover, opaque_hover
        opaque_hover_value = opaque_hover["contents"]["value"]
        assert opaque_hover_value.startswith(
            "```gti\n[[c_opaque]]\nstruct NativeHandle;\n```"
        ), opaque_hover
        assert "*opaque C handle: address-only through raw pointers*" in (
            opaque_hover_value
        ), opaque_hover
        assert "transfer-capable" not in opaque_hover_value, opaque_hover
        assert "share-capable" not in opaque_hover_value, opaque_hover
        opaque_name = source.index("NativeHandle")
        assert opaque_hover["range"] == {
            "start": lsp_position(source, opaque_name),
            "end": lsp_position(source, opaque_name + len("NativeHandle")),
        }, opaque_hover

        opaque_use = source.index(
            "NativeHandle", opaque_name + len("NativeHandle")
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 21,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, opaque_use + 1),
                },
            }
        )
        opaque_definition = session.receive_until(
            lambda message: message.get("id") == 21
        )["result"]
        assert opaque_definition and opaque_definition["uri"] == uri, (
            opaque_definition
        )
        assert opaque_definition["range"] == {
            "start": lsp_position(source, opaque_name),
            "end": lsp_position(source, opaque_name + len("NativeHandle")),
        }, opaque_definition

        c_string_name = source.index("c_string")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 22,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, c_string_name + 1),
                },
            }
        )
        c_string_hover = session.receive_until(
            lambda message: message.get("id") == 22
        )["result"]
        assert c_string_hover and "c_string" in json.dumps(c_string_hover), (
            c_string_hover
        )

        native_handles_name = source.index("handles(int32_t")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 23,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, native_handles_name + 1),
                },
            }
        )
        native_array_hover = session.receive_until(
            lambda message: message.get("id") == 23
        )["result"]
        assert native_array_hover and "[[c_array(count)]]" in json.dumps(
            native_array_hover
        ), native_array_hover
        assert "link_name" in json.dumps(native_array_hover) and (
            "gti_native_handles" in json.dumps(native_array_hover)
        ), native_array_hover

        count_attribute = source.index("count)")
        count_parameter = source.index("count);", count_attribute)
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 24,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, count_attribute + 1),
                },
            }
        )
        count_definition = session.receive_until(
            lambda message: message.get("id") == 24
        )["result"]
        assert count_definition and count_definition["range"] == {
            "start": lsp_position(source, count_parameter),
            "end": lsp_position(source, count_parameter + len("count")),
        }, count_definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 3)[
                "result"
            ]["data"]
        )
        attribute_position = lsp_position(source, source.index("c_abi"))
        assert tokens[(attribute_position["line"], attribute_position["character"])][
            "type"
        ] == attribute_type
        opaque_attribute_position = lsp_position(source, source.index("c_opaque"))
        assert tokens[
            (
                opaque_attribute_position["line"],
                opaque_attribute_position["character"],
            )
        ]["type"] == attribute_type
        c_array_position = lsp_position(source, source.index("c_array"))
        assert tokens[(c_array_position["line"], c_array_position["character"])][
            "type"
        ] == attribute_type
        link_name_position = lsp_position(source, source.index("link_name"))
        assert tokens[(link_name_position["line"], link_name_position["character"])][
            "type"
        ] == attribute_type
        count_attribute_position = lsp_position(source, count_attribute)
        assert tokens[
            (
                count_attribute_position["line"],
                count_attribute_position["character"],
            )
        ]["type"] == parameter_type
        opaque_name_position = lsp_position(source, opaque_name)
        assert tokens[
            (opaque_name_position["line"], opaque_name_position["character"])
        ]["type"] == struct_type

        invalid_source = (
            "[[c_abi]] struct Bad { char value; };\n"
            "int main() { return 0; }\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]
        diagnostic = next(
            item
            for item in invalid["diagnostics"]
            if item.get("code") == "GTI-S2064"
        )
        field_type = invalid_source.index("char")
        assert diagnostic["range"] == {
            "start": lsp_position(invalid_source, field_type),
            "end": lsp_position(invalid_source, field_type + len("char")),
        }, diagnostic
        assert "fixes" not in diagnostic.get("data", {}), diagnostic

        invalid_array_source = (
            "[[c_abi]] struct Bad { char values[4]; };\n"
            "int main() { return 0; }\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": invalid_array_source}],
                },
            }
        )
        invalid_array = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )["params"]
        array_diagnostic = next(
            item
            for item in invalid_array["diagnostics"]
            if item.get("code") == "GTI-S2070"
        )
        array_type = invalid_array_source.index("char")
        assert array_diagnostic["range"] == {
            "start": lsp_position(invalid_array_source, array_type),
            "end": lsp_position(
                invalid_array_source, array_type + len("char")
            ),
        }, array_diagnostic
        assert array_diagnostic["data"]["phase"] == "semantics", (
            array_diagnostic
        )
        assert "fixes" not in array_diagnostic.get("data", {}), array_diagnostic

        invalid_opaque_source = (
            "[[c_opaque]] struct Bad { int32_t value; };\n"
            "int main() { return 0; }\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": invalid_opaque_source}],
                },
            }
        )
        invalid_opaque = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
        )["params"]
        opaque_diagnostic = next(
            item
            for item in invalid_opaque["diagnostics"]
            if item.get("code") == "GTI-S2065"
        )
        opaque_name = invalid_opaque_source.index("Bad")
        assert opaque_diagnostic["range"] == {
            "start": lsp_position(invalid_opaque_source, opaque_name),
            "end": lsp_position(
                invalid_opaque_source, opaque_name + len("Bad")
            ),
        }, opaque_diagnostic
        assert "fixes" not in opaque_diagnostic.get("data", {}), opaque_diagnostic

        opaque_operation_source = (
            "[[c_opaque]] struct NativeHandle;\n"
            "extern \"C\" { NativeHandle* native_open(); }\n"
            "int main() { NativeHandle* handle = native_open(); "
            "unsafe { *handle; } return 0; }\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 5},
                    "contentChanges": [{"text": opaque_operation_source}],
                },
            }
        )
        invalid_opaque_operation = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 5
        )["params"]
        operation_diagnostic = next(
            item
            for item in invalid_opaque_operation["diagnostics"]
            if item.get("code") == "GTI-S2065"
        )
        dereference = opaque_operation_source.index("*handle")
        assert operation_diagnostic["range"] == {
            "start": lsp_position(opaque_operation_source, dereference),
            "end": lsp_position(opaque_operation_source, dereference + 1),
        }, operation_diagnostic
        assert "Opaque C handle" in operation_diagnostic["message"], (
            operation_diagnostic
        )
        assert operation_diagnostic["data"]["phase"] == "semantics", (
            operation_diagnostic
        )
        assert "fixes" not in operation_diagnostic.get("data", {}), (
            operation_diagnostic
        )

        incomplete_source = "[[c_abi]] struct Incomplete {\n  int32_t value;\n"
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 6},
                    "contentChanges": [{"text": incomplete_source}],
                },
            }
        )
        incomplete = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 6
        )["params"]
        assert any(
            item.get("code") == "GTI-P0001"
            for item in incomplete["diagnostics"]
        ), incomplete
    finally:
        session.close()


def test_native_callback_tooling(executable, root):
    source = (
        "[[c_opaque]] struct NativeWindow;\n"
        "using Callback=(NativeWindow*,int32_t)->void;\n"
        "extern \"C\" { Callback set_callback(Callback callback); }\n"
        "void on_event(NativeWindow* window, int32_t event) {}\n"
        "int main() { unsafe { [[discard]] set_callback(on_event); } "
        "return 0; }\n"
    )
    path = root / "native-callback-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        assert not has_error_diagnostics(publication["params"]), publication

        alias_use = source.index("Callback set_callback")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, alias_use + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert hover and "Callback" in json.dumps(hover), hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        formatting = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert formatting and (
            "using Callback = (NativeWindow*, int32_t) -> void;"
            in formatting[0]["newText"]
        ), formatting

        invalid_source = (
            "using Callback = (int32_t) -> void;\n"
            "void wrong(c_string value) {}\n"
            "int main() { Callback callback = wrong; return 0; }\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]["diagnostics"]
        assert any(item.get("code") == "GTI-S2076" for item in invalid), invalid
    finally:
        session.close()


def test_protocol_input_validation(executable):
    for header in (
        b"Content-Length: -1\r\n\r\n",
        b"Content-Length: 16777217\r\n\r\n",
        b"Content-Length: 1x\r\n\r\n",
        b"Content-Length: 0\r\nContent-Length: 0\r\n\r\n",
    ):
        process = subprocess.run(
            [executable],
            input=header,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
            timeout=5,
        )
        assert process.returncode == 0, process.stderr.decode(errors="replace")
        assert b"uncaught exception" not in process.stderr

    malformed = subprocess.run(
        [executable],
        input=b"Content-Length: 1\r\n\r\n{",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
        timeout=5,
    )
    assert malformed.returncode == 0, malformed.stderr.decode(errors="replace")
    assert decode_messages(malformed.stdout)[0]["error"]["code"] == -32700

    invalid_utf8_payload = b'{"jsonrpc":"2.0","id":"\xff"}'
    invalid_utf8 = subprocess.run(
        [executable],
        input=(
            b"Content-Length: "
            + str(len(invalid_utf8_payload)).encode()
            + b"\r\n\r\n"
            + invalid_utf8_payload
        ),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
        timeout=5,
    )
    assert invalid_utf8.returncode == 0, invalid_utf8.stderr.decode(
        errors="replace"
    )
    assert decode_messages(invalid_utf8.stdout)[0]["error"]["code"] == -32700


def test_canonical_document_identity(executable, root):
    real_path = root / "canonical-library.gti"
    alias_path = root / "canonical-alias.gti"
    entry_path = root / "canonical-root.gti"
    dependency_source = "export module canonical_library;\nexport int overlay_value() { return 1; }\n"
    entry_source = (
        'import "canonical-alias.gti";\n'
        "int main() { return overlay_value(); }\n"
    )
    real_path.write_text(dependency_source, encoding="utf-8")
    alias_path.symlink_to(real_path.name)
    entry_path.write_text(entry_source, encoding="utf-8")
    entry_uri = entry_path.resolve().as_uri()
    alias_uri = alias_path.absolute().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        for uri, source in (
            (entry_uri, entry_source),
            (alias_uri, dependency_source),
        ):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": uri,
                            "languageId": "gti",
                            "version": 1,
                            "text": source,
                        }
                    },
                }
            )
            session.receive_until(
                lambda message, expected=uri: message.get("method")
                == "textDocument/publishDiagnostics"
                and message.get("params", {}).get("uri") == expected
            )

        use = entry_source.index("overlay_value")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": entry_uri},
                    "position": lsp_position(entry_source, use + 1),
                },
            }
        )
        initial_definition = session.receive_until(
            lambda message: message.get("id") == 2
        )["result"]
        assert initial_definition["uri"] == alias_uri, initial_definition

        renamed_source = "export module canonical_library;\nexport int renamed_value() { return 1; }\n"
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": alias_uri, "version": 2},
                    "contentChanges": [{"text": renamed_source}],
                },
            }
        )
        root_diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message.get("params", {}).get("uri") == entry_uri
            and any(
                diagnostic.get("code") == "GTI-S2001"
                for diagnostic in message.get("params", {}).get("diagnostics", [])
            )
        )
        assert any(d.get("code") == "GTI-S2001" and "overlay_value" in d["message"]
                   for d in root_diagnostics["params"]["diagnostics"])
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": entry_uri},
                    "position": lsp_position(entry_source, use + 1),
                },
            }
        )
        assert session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ] is None
    finally:
        session.close()


def test_watched_dependency_reanalysis(executable, root):
    dependency_path = root / "watched-library.gti"
    entry_path = root / "watched-root.gti"
    dependency_source = (
                            'export module watched_library;\n'
                            'export int watched_value() { return 1; }\n'
                        )
    entry_source = (
        'import "watched-library.gti";\n'
        "int main() { return watched_value(); }\n"
    )
    dependency_path.write_text(dependency_source, encoding="utf-8")
    entry_path.write_text(entry_source, encoding="utf-8")
    entry_uri = entry_path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "workspace": {
                            "didChangeWatchedFiles": {"dynamicRegistration": True}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        registration = session.receive_until(
            lambda message: message.get("method") == "client/registerCapability"
        )
        watchers = registration["params"]["registrations"][0]["registerOptions"][
            "watchers"
        ]
        assert watchers[:4] == [
            {"globPattern": "**/*.gti"},
            {"globPattern": "**/gti.toml"},
            {"globPattern": "**/gti.lock"},
            {"globPattern": "**/module-map.json"},
        ]
        assert len(watchers) == 5, watchers
        assert pathlib.Path(watchers[4]["globPattern"]).is_absolute(), watchers
        assert pathlib.Path(watchers[4]["globPattern"]).name == "module-map.json", watchers
        session.send(
            {
                "jsonrpc": "2.0",
                "id": registration["id"],
                "result": None,
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": entry_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": entry_source,
                    }
                },
            }
        )
        initial = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message.get("params", {}).get("uri") == entry_uri
        )
        assert not has_error_diagnostics(initial["params"])

        dependency_path.write_text(
            (
                'export module watched_library;\n'
                'export int renamed_watched_value() { return 1; }\n'
            ), encoding="utf-8"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "workspace/didChangeWatchedFiles",
                "params": {
                    "changes": [
                        {"uri": dependency_path.resolve().as_uri(), "type": 2}
                    ]
                },
            }
        )
        changed = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message.get("params", {}).get("uri") == entry_uri
            and any(
                diagnostic.get("code") == "GTI-S2001"
                for diagnostic in message.get("params", {}).get("diagnostics", [])
            )
        )
        assert any(d.get("code") == "GTI-S2001" and "watched_value" in d["message"]
                   for d in changed["params"]["diagnostics"])
    finally:
        session.close()


def test_pending_semantic_request_cancellation(executable, root):
    source = "".join(
        f"int queued_{index} = {index};\n"
        for index in range(SLOW_DOCUMENT_GLOBALS)
    )
    last = f"queued_{SLOW_DOCUMENT_GLOBALS - 1}"
    source += f"int main() {{ return {last}; }}\n"
    path = root / "cancel-semantic-request.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        use = source.rindex(last)
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, use + 1),
                },
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "$/cancelRequest",
                "params": {"id": 2},
            }
        )
        canceled = session.receive_until(lambda message: message.get("id") == 2)
        assert canceled["error"]["code"] == -32800, canceled
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message.get("params", {}).get("uri") == uri
            and message.get("params", {}).get("version") == 1
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, use + 1),
                },
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "$/cancelRequest",
                "params": {"id": 3},
            }
        )
        canceled_completion = session.receive_until(
            lambda message: message.get("id") == 3
        )
        assert canceled_completion["error"]["code"] == -32800, canceled_completion
    finally:
        session.close()


def initialize_session(session, capabilities=None):
    session.send(
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {"capabilities": capabilities or {}},
        }
    )
    session.receive_until(lambda message: message.get("id") == 1)
    session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})


def full_change(uri, version, source):
    return {
        "jsonrpc": "2.0",
        "method": "textDocument/didChange",
        "params": {
            "textDocument": {"uri": uri, "version": version},
            "contentChanges": [{"text": source}],
        },
    }


def assert_no_message(session, predicate, timeout):
    # Succeeds only when nothing matching arrives within `timeout`; other
    # messages received meanwhile are consumed.
    try:
        unexpected = session.receive_until(predicate, timeout=timeout)
    except AssertionError as error:
        assert "timed out" in str(error), error
        return
    raise AssertionError(f"unexpected message: {unexpected}")


def is_refresh(message):
    return message.get("method") == "workspace/semanticTokens/refresh"


def test_edits_keep_diagnostics_until_replaced(executable, root):
    # An edit publishes nothing by itself. The dependant's error stays in the
    # editor while its re-analysis runs, and the first publication after the
    # edit is the new result, never an empty interim set.
    dependency_path = root / "retained-lib.gti"
    entry_path = root / "retained-root.gti"
    dependency_source = (
                            'export module retained_lib;\n'
                            'export int retained_value() { return 1; }\n'
                        )
    entry_source = (
        'import "retained-lib.gti";\n'
        "int main() { return retained_value() + missing_name; }\n"
    )
    dependency_path.write_text(dependency_source, encoding="utf-8")
    entry_path.write_text(entry_source, encoding="utf-8")
    dependency_uri = dependency_path.resolve().as_uri()
    entry_uri = entry_path.resolve().as_uri()
    session = LspSession(
        executable, environment=dict(os.environ, GTI_LSP_UPDATE_DEBOUNCE_MS="0")
    )
    try:
        initialize_session(session)
        open_document(session, dependency_uri, dependency_source)
        opened = open_document(
            session, entry_uri, entry_source, expect_clean=False
        )
        assert has_error_diagnostics(opened["params"]), opened

        def publications_for(uri, received):
            def matches(message):
                if message.get("method") == "textDocument/publishDiagnostics":
                    received.append(message)
                    return message["params"]["uri"] == uri
                return False

            return matches

        # A dependency edit that changes nothing the root sees.
        received = []
        session.send(
            full_change(dependency_uri, 2, dependency_source + "// edited\n")
        )
        republished = session.receive_until(publications_for(entry_uri, received))
        assert has_error_diagnostics(republished["params"]), republished
        assert republished["params"]["version"] == 1, republished
        assert [
            message for message in received if message["params"]["uri"] == entry_uri
        ] == [republished], received

        # The root's own edit keeps the error; its first publication is the
        # new version's result.
        received = []
        session.send(full_change(entry_uri, 2, entry_source + "// edited\n"))
        republished = session.receive_until(publications_for(entry_uri, received))
        assert republished["params"]["version"] == 2, republished
        assert has_error_diagnostics(republished["params"]), republished
        assert [
            message for message in received if message["params"]["uri"] == entry_uri
        ] == [republished], received
    finally:
        session.close()


def test_dependency_reanalysis_refreshes_tokens_only_when_changed(
    executable, root
):
    # A client re-requests tokens after its own edits, so publication never
    # asks for a refresh then. After a dependency edit the server compares the
    # dependant's new tokens with the ones the client holds and requests one
    # refresh only when they differ.
    dependency_path = root / "refresh-lib.gti"
    entry_path = root / "refresh-root.gti"
    dependency_source = (
                            'export module refresh_lib;\n'
                            'export int shared_counter = 1;\n'
                        )
    entry_source = (
        'import "refresh-lib.gti";\n'
        "int main() { return shared_counter; }\n"
    )
    dependency_path.write_text(dependency_source, encoding="utf-8")
    entry_path.write_text(entry_source, encoding="utf-8")
    dependency_uri = dependency_path.resolve().as_uri()
    entry_uri = entry_path.resolve().as_uri()
    session = LspSession(
        executable, environment=dict(os.environ, GTI_LSP_UPDATE_DEBOUNCE_MS="0")
    )
    try:
        initialize_session(
            session,
            {"workspace": {"semanticTokens": {"refreshSupport": True}}},
        )
        open_document(session, dependency_uri, dependency_source)
        open_document(session, entry_uri, entry_source)
        assert_no_message(session, is_refresh, timeout=0.5)

        use = lsp_position(entry_source, entry_source.index("shared_counter;"))

        def root_tokens(request_id):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/semanticTokens/full",
                    "params": {"textDocument": {"uri": entry_uri}},
                }
            )
            data = session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]["data"]
            return semantic_tokens_by_position(data)

        held = root_tokens(2)
        assert held[(use["line"], use["character"])]["modifiers"] & 4, held

        # A dependency edit that leaves the root's tokens unchanged.
        session.send(
            full_change(dependency_uri, 2, dependency_source + "// note\n")
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == entry_uri
        )
        assert_no_message(session, is_refresh, timeout=1.0)
        assert root_tokens(3) == held

        # The global becomes mutable, so the root's use loses `readonly`.
        session.send(full_change(dependency_uri, 3, dependency_source.replace("export int", "export mut int")))
        refresh = session.receive_until(is_refresh, timeout=10)
        session.send({"jsonrpc": "2.0", "id": refresh["id"], "result": None})
        assert_no_message(session, is_refresh, timeout=0.5)
        changed = root_tokens(4)
        assert not changed[(use["line"], use["character"])]["modifiers"] & 4, changed

        # The root's own edit: the client re-requests on its own, no refresh.
        session.send(full_change(entry_uri, 2, entry_source + "// edited\n"))
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == entry_uri
            and message["params"].get("version") == 2
        )
        assert_no_message(session, is_refresh, timeout=0.5)
    finally:
        session.close()


def test_update_debounce_coalesces_edits(executable, root):
    # A burst of edits is analysed once, from its final text, after the wait;
    # a semantic request waiting on the document ends the wait at once.
    path = root / "debounce.gti"
    source = "int debounce_value() { return 1; }\n"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    trace_path = root / "debounce-trace.jsonl"
    trace_path.unlink(missing_ok=True)
    session = LspSession(
        executable,
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_UPDATE_DEBOUNCE_MS="2000",
            GTI_LSP_ANALYSIS_WORKERS="1",
        ),
    )
    closed = False
    try:
        initialize_session(session)
        open_document(session, uri, source)
        last_version = 6
        for version in range(2, last_version + 1):
            session.send(full_change(uri, version, source + f"// edit {version}\n"))
            time.sleep(0.05)
        final = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == last_version,
            timeout=30,
        )
        assert not has_error_diagnostics(final["params"]), final

        edited = "// hovered\n" + source
        position = lsp_position(edited, edited.index("debounce_value"))
        session.send(full_change(uri, 7, edited))
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": position,
                },
            }
        )
        start = time.monotonic()
        hover = session.receive_until(lambda message: message.get("id") == 2)
        assert hover.get("result") is not None, hover
        # Declaration hover can answer before the worker records the analysis.
        # Full semantic tokens require the current snapshot. Check the moved
        # declaration before shutdown, which cancels any outstanding work.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        reply = session.receive_until(lambda message: message.get("id") == 3)
        elapsed = time.monotonic() - start
        tokens = semantic_tokens_by_position(reply["result"]["data"])
        name_token = tokens[(position["line"], position["character"])]
        assert name_token["length"] == len("debounce_value"), name_token
        assert elapsed < 1.5, elapsed
        session.close()
        closed = True
        generations = [
            record["generation"]
            for record in (
                json.loads(line)
                for line in trace_path.read_text(encoding="utf-8").splitlines()
            )
            if record["kind"] == "analysis"
        ]
        assert generations == [1, last_version, 7], generations
    finally:
        if not closed:
            session.close()


AUDIT_SOURCE = (
    "int main() {\n"
    "  mut const int* pointer = nullptr;\n"
    "  { int value = 7; pointer = &value; }\n"
    "  unsafe { return *pointer; }\n"
    "}\n"
)


def publication_for(session, uri, version, timeout=30):
    return session.receive_until(
        lambda message: message.get("method") == "textDocument/publishDiagnostics"
        and message["params"]["uri"] == uri
        and message["params"].get("version") == version,
        timeout=timeout,
    )["params"]["diagnostics"]


def audit_codes(diagnostics):
    return sorted(
        item["code"]
        for item in diagnostics
        if item.get("code", "").startswith("GTI-S210")
    )


def analysis_kinds(trace_path):
    return [
        (record["kind"], record["generation"])
        for record in (
            json.loads(line)
            for line in trace_path.read_text(encoding="utf-8").splitlines()
        )
        if record["kind"] in ("analysis", "audit")
    ]


def test_raw_pointer_audit_runs_in_background(executable, root):
    # The edit-path result never carries audit findings; the background audit
    # publishes them afterwards as additions to the same version.
    path = root / "audit-background.gti"
    path.write_text(AUDIT_SOURCE, encoding="utf-8")
    uri = path.resolve().as_uri()
    trace_path = root / "audit-background-trace.jsonl"
    trace_path.unlink(missing_ok=True)
    session = LspSession(
        executable,
        ["--raw-pointer-audit=warn"],
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_AUDIT_QUIET_MS="0",
        ),
    )
    closed = False
    try:
        initialize_session(session)
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": AUDIT_SOURCE,
                    }
                },
            }
        )
        first = publication_for(session, uri, 1)
        assert audit_codes(first) == [], first
        second = publication_for(session, uri, 1)
        assert audit_codes(second) == ["GTI-S2101"], second
        # The addition is published with the ordinary result, not instead of it.
        assert all(item.get("severity") == 2 for item in second), second
        session.close()
        closed = True
        assert analysis_kinds(trace_path) == [("analysis", 1), ("audit", 1)]
    finally:
        if not closed:
            session.close()


def test_raw_pointer_audit_waits_for_quiet_or_save(executable, root):
    # An audit waits for the quiet period; an edit meanwhile replaces it with
    # the newer generation's audit, and saving starts that one immediately.
    path = root / "audit-save.gti"
    path.write_text(AUDIT_SOURCE, encoding="utf-8")
    uri = path.resolve().as_uri()
    trace_path = root / "audit-save-trace.jsonl"
    trace_path.unlink(missing_ok=True)
    session = LspSession(
        executable,
        ["--raw-pointer-audit=warn"],
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_AUDIT_QUIET_MS="60000",
            GTI_LSP_UPDATE_DEBOUNCE_MS="0",
        ),
    )
    closed = False
    try:
        initialize_session(session)
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": AUDIT_SOURCE,
                    }
                },
            }
        )
        assert audit_codes(publication_for(session, uri, 1)) == []
        edited = AUDIT_SOURCE + "// edited\n"
        session.send(full_change(uri, 2, edited))
        assert audit_codes(publication_for(session, uri, 2)) == []
        # Nothing has been audited: the quiet period is a minute long.
        assert_no_message(
            session,
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics",
            timeout=0.5,
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didSave",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        saved = publication_for(session, uri, 2)
        assert audit_codes(saved) == ["GTI-S2101"], saved
        session.close()
        closed = True
        # Only the saved generation was audited; the superseded one never ran.
        assert analysis_kinds(trace_path) == [
            ("analysis", 1),
            ("analysis", 2),
            ("audit", 2),
        ], analysis_kinds(trace_path)
    finally:
        if not closed:
            session.close()


def test_editor_hir_scope_follows_open_file(executable, root):
    # Editor HIR lowers the open file's declarations and what they reach. A
    # concrete instance that only unreached library code requests is not
    # reported; once the open file reaches that code, its diagnostic appears
    # in the library file exactly as `gti check` reports it.
    library_path = root / "scope-lib.gti"
    entry_path = root / "scope-root.gti"
    library_source = (
        (
            'export module scope_lib;\n'
            'export class Bound<T, uint64_t N> {\n'
            '  static_assert(N <= uint64_t(4), "capacity too large");\n'
            ' public: Bound() = default; };\n'
            'export int lib_only() {\n'
            '  Bound<int32_t, 5> value{};\n'
            '  return 0;\n'
            '}\n'
        )
    )
    entry_source = (
        'import "scope-lib.gti";\n'
        "int main() {\n"
        "  Bound<int32_t, 4> value{};\n"
        "  return 0;\n"
        "}\n"
    )
    library_path.write_text(library_source, encoding="utf-8")
    entry_path.write_text(entry_source, encoding="utf-8")
    library_uri = library_path.resolve().as_uri()
    entry_uri = entry_path.resolve().as_uri()
    session = LspSession(
        executable, environment=dict(os.environ, GTI_LSP_UPDATE_DEBOUNCE_MS="0")
    )
    try:
        initialize_session(session)
        received = []

        def library_publication(message):
            if message.get("method") == "textDocument/publishDiagnostics":
                received.append(message["params"])
            return (
                message.get("method") == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == entry_uri
            )

        open_document(session, entry_uri, entry_source)
        # Nothing the open file reaches instantiates Bound<int32_t, 5>.
        assert_no_message(
            session,
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == library_uri
            and bool(message["params"]["diagnostics"]),
            timeout=0.5,
        )

        reaching = entry_source.replace("return 0;", "return lib_only();")
        session.send(full_change(entry_uri, 2, reaching))
        failed = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == library_uri
            and any(
                item.get("code") == "GTI-S2079"
                for item in message["params"]["diagnostics"]
            )
        )["params"]["diagnostics"]
        failure = next(item for item in failed if item["code"] == "GTI-S2079")
        assert "capacity too large" in failure["message"], failure
        assert failure["range"]["start"] == lsp_position(
            library_source, library_source.index("N <= uint64_t(4)")
        ), failure
    finally:
        session.close()


def test_instance_reuse_across_snapshots(executable, root):
    # Library-only concrete instance analyses from one snapshot are reused by
    # the next (InstanceAnalysisCache). Reuse is invisible: diagnostics,
    # semantic tokens, hover and definition in the open file are unchanged,
    # and editing a library unit invalidates every reusable instance.
    source = (
        "import std.string;\n"
        "import std.vector;\n"
        "import std.set;\n"
        "int main() {\n"
        "  mut std::vector<std::string> names{};\n"
        '  names.push_back(std::string("ada"));\n'
        "  mut std::set<std::string> seen{};\n"
        "  for (auto& name : names) {\n"
        "    [[discard]] seen.insert(name.clone());\n"
        "  }\n"
        "  return seen.size() == std::size_t(1) ? 0 : 1;\n"
        "}\n"
    )
    path = root / "instance-reuse.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    library_path = (discover_standard_library_root(executable) / "std" / "vector.gti").resolve()
    library_uri = library_path.as_uri()
    trace_path = root / "instance-reuse-trace.jsonl"
    trace_path.unlink(missing_ok=True)

    def root_analyses():
        if not trace_path.exists():
            return []
        return [
            record
            for record in (
                json.loads(line)
                for line in trace_path.read_text(encoding="utf-8").splitlines()
            )
            if record["kind"] == "analysis" and record["uri"] == uri
        ]

    def wait_for_analyses(count):
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            records = root_analyses()
            if len(records) >= count:
                return records
            time.sleep(0.05)
        raise AssertionError(f"timed out waiting for {count} analyses: {root_analyses()}")

    # The new borrow checker takes nothing from the session: it has to judge
    # every body itself. Only the repeated requests of one analysis share a result.
    judges_all = os.environ.get("GTI_NATIVE_BORROW_CHECK") == "1"

    def check_only_local_reuse(record):
        assert record["instanceSessionHits"] == 0, record
        assert record["instanceCache"]["entries"] == 0, record
        assert record["instanceReuseHits"] == record["instanceLocalHits"], record

    session = LspSession(
        executable,
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_UPDATE_DEBOUNCE_MS="0",
            GTI_LSP_ANALYSIS_WORKERS="1",
        ),
    )
    next_id = [10]

    def request(method, params):
        next_id[0] += 1
        identifier = next_id[0]
        session.send(
            {"jsonrpc": "2.0", "id": identifier, "method": method, "params": params}
        )
        return session.receive_until(
            lambda message: message.get("id") == identifier, timeout=30
        )["result"]

    push_back = source.index("push_back") + 1

    def queries():
        tokens = request(
            "textDocument/semanticTokens/full", {"textDocument": {"uri": uri}}
        )["data"]
        hover = request(
            "textDocument/hover",
            {"textDocument": {"uri": uri}, "position": lsp_position(source, push_back)},
        )
        definition = request(
            "textDocument/definition",
            {"textDocument": {"uri": uri}, "position": lsp_position(source, push_back)},
        )
        return tokens, hover, definition

    try:
        initialize_session(session)
        open_document(session, uri, source)
        first = wait_for_analyses(1)[-1]
        if judges_all:
            check_only_local_reuse(first)
        else:
            assert first["instanceReuseHits"] == 0, first
        assert first["instanceReuseStores"] > 0, first
        tokens, hover, definition = queries()
        assert tokens, tokens
        assert "push_back" in json.dumps(hover), hover
        locations = definition if isinstance(definition, list) else [definition]
        assert any(
            location["uri"].endswith("/std/vector.gti") for location in locations
        ), definition

        # An unchanged library: the next snapshot reuses every stored instance.
        # A trailing blank line changes no token, so every query must agree.
        edited = source + "\n"
        session.send(full_change(uri, 2, edited))
        diagnostics = publication_for(session, uri, 2)
        assert not any(item.get("severity", 1) == 1 for item in diagnostics)
        second = wait_for_analyses(2)[-1]
        if judges_all:
            check_only_local_reuse(second)
        else:
            assert second["instanceReuseHits"] == first["instanceReuseStores"], second
            assert second["instanceReuseMisses"] == 0, second
            assert second["instanceCache"]["entries"] > 0, second
        assert queries() == (tokens, hover, definition)

        # Editing a library unit selects another library generation.
        library_source = library_path.read_text(encoding="utf-8")
        open_document(
            session,
            library_uri,
            library_source + "\nnamespace std { int edited_unit() { return 1; } }\n",
            expect_clean=False,
        )
        third = wait_for_analyses(3)[-1]
        if judges_all:
            check_only_local_reuse(third)
        else:
            assert third["instanceReuseHits"] == 0, third
        assert third["instanceReuseStores"] > 0, third
        assert queries() == (tokens, hover, definition)
    finally:
        session.close()


def test_preamble_across_snapshots(executable, root):
    # The standard-library prefix is analysed once (SemanticPreambleCache) and
    # every later snapshot of the same include graph resumes from it. A
    # snapshot that finds no preamble is analysed without one and the build
    # runs on the preamble worker, so the first diagnostics never wait for a
    # complete analysis of the library. The preamble is invisible: diagnostics,
    # semantic tokens, hover and definition are unchanged, and editing a
    # library unit builds a new preamble.
    source = (
        "import std.string;\n"
        "import std.vector;\n"
        "int main() {\n"
        "  mut std::vector<std::string> names{};\n"
        '  names.push_back(std::string("ada"));\n'
        "  return names.size() == std::size_t(1) ? 0 : 1;\n"
        "}\n"
    )
    path = root / "preamble-snapshots.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    library_path = (
        discover_standard_library_root(executable) / "std" / "vector.gti"
    ).resolve()
    library_uri = library_path.as_uri()
    trace_path = root / "preamble-trace.jsonl"
    trace_path.unlink(missing_ok=True)

    def root_analyses(kinds=("analysis",)):
        if not trace_path.exists():
            return []
        return [
            record
            for record in (
                json.loads(line)
                for line in trace_path.read_text(encoding="utf-8").splitlines()
            )
            if record["kind"] in kinds and record["uri"] == uri
        ]

    def wait_for_record(kinds, predicate):
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            matches = [record for record in root_analyses(kinds) if predicate(record)]
            if matches:
                return matches[-1]
            time.sleep(0.05)
        raise AssertionError(f"timed out waiting for {kinds}: {root_analyses(kinds)}")

    def wait_for_analyses(count):
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            records = root_analyses()
            if len(records) >= count:
                return records
            time.sleep(0.05)
        raise AssertionError(f"timed out waiting for {count} analyses: {root_analyses()}")

    session = LspSession(
        executable,
        environment=dict(
            os.environ,
            GTI_LSP_FRONTEND_TRACE=str(trace_path),
            GTI_LSP_UPDATE_DEBOUNCE_MS="0",
            GTI_LSP_ANALYSIS_WORKERS="1",
        ),
    )
    next_id = [20]

    def request(method, params):
        next_id[0] += 1
        identifier = next_id[0]
        session.send(
            {"jsonrpc": "2.0", "id": identifier, "method": method, "params": params}
        )
        return session.receive_until(
            lambda message: message.get("id") == identifier, timeout=30
        )["result"]

    push_back = source.index("push_back") + 1

    def queries():
        tokens = request(
            "textDocument/semanticTokens/full", {"textDocument": {"uri": uri}}
        )["data"]
        hover = request(
            "textDocument/hover",
            {"textDocument": {"uri": uri}, "position": lsp_position(source, push_back)},
        )
        definition = request(
            "textDocument/definition",
            {"textDocument": {"uri": uri}, "position": lsp_position(source, push_back)},
        )
        return tokens, hover, definition

    try:
        initialize_session(session)
        open_document(session, uri, source)
        first = wait_for_analyses(1)[-1]
        assert first["preambleBuilds"] == 0, first
        assert first["preambleDeferrals"] == 1, first
        assert first["preambleAdoptions"] == 0, first
        built = wait_for_record(
            ("preamble",), lambda record: record["generation"] == first["generation"]
        )
        assert built["preambleBuilds"] == 1, built
        # Answered from the bounded snapshot; the adopting snapshot must agree.
        tokens, hover, definition = queries()
        assert tokens, tokens
        assert "push_back" in json.dumps(hover), hover
        locations = definition if isinstance(definition, list) else [definition]
        assert any(
            location["uri"].endswith("/std/vector.gti") for location in locations
        ), definition

        edited = source + "\n"
        session.send(full_change(uri, 2, edited))
        diagnostics = publication_for(session, uri, 2)
        assert not any(item.get("severity", 1) == 1 for item in diagnostics)
        second = wait_for_analyses(2)[-1]
        assert second["preambleBuilds"] == 0, second
        assert second["preambleDeferrals"] == 0, second
        assert second["preambleAdoptions"] == 1, second
        assert second["preambleCache"]["hits"] >= 1, second
        assert second["preambleBodies"] > second["preambleReachedBodies"] > 0, second
        assert queries() == (tokens, hover, definition)

        # A reached library body's diagnostics are reported like gti check's.
        broken = source.replace(
            "return names.size()", "return std::size_t(names.size()) + missing_name"
        )
        session.send(full_change(uri, 3, broken))
        failed = publication_for(session, uri, 3)
        assert any(item.get("code") == "GTI-S2001" for item in failed), failed
        third = wait_for_analyses(3)[-1]
        assert third["preambleBuilds"] == 0, third
        assert third["preambleAdoptions"] == 1, third

        library_source = library_path.read_text(encoding="utf-8")
        open_document(
            session,
            library_uri,
            library_source + "\nnamespace std { int edited_unit() { return 1; } }\n",
            expect_clean=False,
        )
        # Opening the library re-analyses its dependant, which finds no
        # preamble for the edited unit and defers a new build; a snapshot
        # after that build adopts it.
        session.send(full_change(uri, 4, edited))
        publication_for(session, uri, 4)
        rebuilt = wait_for_record(
            ("preamble",), lambda record: record["generation"] > third["generation"]
        )
        assert rebuilt["preambleBuilds"] == 1, rebuilt
        session.send(full_change(uri, 5, source))
        publication_for(session, uri, 5)
        later = wait_for_record(
            ("analysis",), lambda record: record["generation"] > rebuilt["generation"]
        )
        assert later["preambleAdoptions"] == 1, later
        assert later["preambleCache"]["entries"] >= 1, later
        assert queries() == (tokens, hover, definition)
    finally:
        session.close()


def test_worker_survives_failed_analysis(executable, root):
    """Analysis that cannot complete must leave the worker and its state usable.

    Publication happens outside the crash guard (docs/architecture/lsp.md), so
    a document whose analysis fails must not wedge `stateMutex` or the worker
    thread. This drives several failing documents through the same worker and
    then requires ordinary analysis and a semantic request to still succeed.
    """
    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

        # Documents that fail source loading: the include target never exists,
        # so analysis stops before producing a snapshot.
        for index in range(3):
            broken_path = root / f"worker-failure-{index}.gti"
            broken_source = (
                f'import "definitely-missing-{index}.gti";\n'
                "int main() { return 0; }\n"
            )
            broken_path.write_text(broken_source, encoding="utf-8")
            broken_uri = broken_path.resolve().as_uri()
            session.send(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": broken_uri,
                            "languageId": "gti",
                            "version": 1,
                            "text": broken_source,
                        }
                    },
                }
            )
            published = session.receive_until(
                lambda message: message.get("method")
                == "textDocument/publishDiagnostics"
                and message.get("params", {}).get("uri") == broken_uri
            )
            assert published["params"]["diagnostics"], published

        # The worker must still analyze a healthy document afterwards.
        healthy_source = "int32_t answer() { return 42; }\nint main() { return 0; }\n"
        healthy_path = root / "worker-recovered.gti"
        healthy_path.write_text(healthy_source, encoding="utf-8")
        healthy_uri = healthy_path.resolve().as_uri()
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": healthy_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": healthy_source,
                    }
                },
            }
        )
        recovered = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message.get("params", {}).get("uri") == healthy_uri
        )
        assert not has_error_diagnostics(recovered["params"]), recovered

        # And shared state must still serve a semantic request, which proves
        # the snapshot map and its mutex were never left locked.
        use = healthy_source.index("answer")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": healthy_uri},
                    "position": lsp_position(healthy_source, use + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)
        assert hover.get("result"), hover
    finally:
        session.close()


def test_contextual_array_hover(executable, root):
    source = (
        "int total<uint64_t N>(int values[N]) { return values[0]; }\n"
        "uint64_t extent<uint64_t N>() { return N; }\n"
        "uint64_t offset<uint64_t N = 3, uint64_t M = N + 2>() { return M; }\n"
        "class Total {\n"
        "public:\n"
        "  Total<uint64_t N>(int values[N]) {}\n"
        "  uint64_t extent<uint64_t N>() { return N; }\n"
        " public: Total() = default; };\n"
        "int main() {\n"
        "  int value = total({1, 2, 3});\n"
        "  Total object = Total({4, 5});\n"
        "  uint64_t selected = extent<4>();\n"
        "  uint64_t member = object.extent<5>();\n"
        "  uint64_t defaulted = offset();\n"
        "  return value + int(selected) + int(member) + int(defaulted) - 15;\n"
        "}\n"
    )
    path = root / "contextual-array-hover.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def hover(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/hover",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]["contents"]["value"]

        declared_function = hover(2, source.index("total<uint64_t") + 1)
        assert declared_function.startswith(
            "```gti\nint32_t total<uint64_t N>(int32_t[N] values)\n```"
        ), declared_function

        selected_function = hover(3, source.index("total({") + 1)
        assert selected_function.startswith(
            "```gti\nint32_t total<3>(int32_t[3] values)\n```"
        ), selected_function

        declared_constructor = hover(4, source.index("Total<uint64_t") + 1)
        assert declared_constructor.startswith(
            "```gti\nTotal<uint64_t N>(int32_t[N] values)\n```"
        ), declared_constructor

        selected_constructor = hover(5, source.index("Total({") + 1)
        assert selected_constructor.startswith(
            "```gti\nTotal::Total<2>(int32_t[2] values)\n```"
        ), selected_constructor

        selected_value = hover(6, source.index("extent<4>") + 1)
        assert selected_value.startswith(
            "```gti\nuint64_t extent<4>()\n```"
        ), selected_value

        selected_method = hover(7, source.index("object.extent<5>") + len("object."))
        assert selected_method.startswith(
            "```gti\nuint64_t Total::extent<5>()\n```"
        ), selected_method

        declared_default = hover(8, source.index("offset<uint64_t") + 1)
        assert declared_default.startswith(
            "```gti\nuint64_t offset<uint64_t N = 3, "
            "uint64_t M = (N + 2)>()\n```"
        ), declared_default

        selected_default = hover(9, source.index("offset();") + 1)
        assert selected_default.startswith(
            "```gti\nuint64_t offset<3, 5>()\n```"
        ), selected_default
    finally:
        session.close()


def test_pack_fold_tooling(executable, root):
    source = (
        "void visit<Value>(uint64_t& fixed, Value& value) {}\n"
        "void visit_all<Values...>(uint64_t& fixed, Values... values) {\n"
        "  (visit(fixed, values), ...);\n"
        "}\n"
    )
    path = root / "pack-fold-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        pack_declaration = source.index(
            "values)", source.index("void visit_all")
        )
        pack_occurrence = source.index("values), ...")

        def request(request_id, method, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": method,
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        hover = request(2, "textDocument/hover", pack_occurrence + 1)
        assert hover is not None, hover
        assert hover["contents"] == {
            "kind": "plaintext",
            "value": "Values...",
        }, hover
        assert hover["range"] == {
            "start": lsp_position(source, pack_occurrence),
            "end": lsp_position(source, pack_occurrence + len("values")),
        }

        definition = request(3, "textDocument/definition", pack_occurrence + 1)
        assert definition == {
            "uri": uri,
            "range": {
                "start": lsp_position(source, pack_declaration),
                "end": lsp_position(source, pack_declaration + len("values")),
            },
        }, definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        tokens = semantic_tokens_by_position(
            session.receive_until(lambda message: message.get("id") == 4)[
                "result"
            ]["data"]
        )
        occurrence_position = lsp_position(source, pack_occurrence)
        occurrence_token = tokens[
            (occurrence_position["line"], occurrence_position["character"])
        ]
        assert token_types[occurrence_token["type"]] == "parameter", (
            token_types,
            occurrence_token,
        )

        truncated = source.replace("), ...);", "), ...;")
        truncated_occurrence = truncated.index("values), ...")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": truncated}],
                },
            }
        )
        diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]["diagnostics"]
        assert any(
            item.get("code") == "GTI-P0001"
            and "after the pack fold ellipsis" in item.get("message", "")
            for item in diagnostics
        ), diagnostics

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(truncated, truncated_occurrence + 1),
                },
            }
        )
        assert session.receive_until(lambda message: message.get("id") == 5)[
            "result"
        ] is None

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        recovered_tokens = session.receive_until(
            lambda message: message.get("id") == 6
        )["result"]["data"]
        assert recovered_tokens
    finally:
        session.close()


def open_document(session, uri, source, expect_clean=True, version=1):
    session.send(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": uri,
                    "languageId": "gti",
                    "version": version,
                    "text": source,
                }
            },
        }
    )
    publication = session.receive_until(
        lambda message: message.get("method") == "textDocument/publishDiagnostics"
        and message["params"]["uri"] == uri
        and message["params"].get("version") == version
    )
    if expect_clean:
        assert not any(
            diagnostic.get("severity", 1) == 1
            for diagnostic in publication["params"]["diagnostics"]
        ), publication
    return publication


def test_references_and_highlights(executable, root):
    dependency_source = (
        (
            'export module references_library;\n'
            'namespace math {\n'
            'export uint64_t twice(uint64_t value) { return value + value; }\n'
            '}\n'
        )
    )
    dependency_path = root / "references-library.gti"
    dependency_path.write_text(dependency_source, encoding="utf-8")
    source = (
        'import "references-library.gti";\n'
        "int main() {\n"
        "  mut uint64_t total = uint64_t(0);\n"
        "  total = math::twice(total);\n"
        "  uint64_t copy = total;\n"
        "  return int(copy);\n"
        "}\n"
    )
    path = root / "references-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        capabilities = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]["capabilities"]
        assert capabilities["referencesProvider"] is True
        assert capabilities["documentHighlightProvider"] is True
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)

        declaration = source.index("total = uint64_t(0)")
        write = source.index("total = math")
        call_argument = source.index("total)")
        read = source.index("total;\n")

        def references(request_id, offset, include_declaration):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/references",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                        "context": {"includeDeclaration": include_declaration},
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        local_references = references(2, write + 1, True)
        assert [entry["range"]["start"] for entry in local_references] == [
            lsp_position(source, declaration),
            lsp_position(source, write),
            lsp_position(source, call_argument),
            lsp_position(source, read),
        ], local_references
        assert all(entry["uri"] == uri for entry in local_references)

        # The declaration site is excluded when the client does not ask
        # for it.
        assert [
            entry["range"]["start"]
            for entry in references(3, declaration + 1, False)
        ] == [
            lsp_position(source, write),
            lsp_position(source, call_argument),
            lsp_position(source, read),
        ]

        call = source.index("twice(total)")
        function_references = references(4, call + 1, True)
        dependency_declaration = dependency_source.index("twice")
        assert function_references == [
            {
                "uri": dependency_path.resolve().as_uri(),
                "range": {
                    "start": lsp_position(
                        dependency_source, dependency_declaration
                    ),
                    "end": lsp_position(
                        dependency_source, dependency_declaration + len("twice")
                    ),
                },
            },
            {
                "uri": uri,
                "range": {
                    "start": lsp_position(source, call),
                    "end": lsp_position(source, call + len("twice")),
                },
            },
        ], function_references
        # Cross-file declarations stay out of the result when excluded; the
        # remaining site is the call in this document.
        assert [entry["uri"] for entry in references(5, call + 1, False)] == [
            uri
        ]

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 6,
                "method": "textDocument/documentHighlight",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, read + 1),
                },
            }
        )
        highlights = session.receive_until(
            lambda message: message.get("id") == 6
        )["result"]
        assert [
            (entry["range"]["start"], entry["kind"]) for entry in highlights
        ] == [
            (lsp_position(source, declaration), 2),
            (lsp_position(source, write), 3),
            (lsp_position(source, call_argument), 2),
            (lsp_position(source, read), 2),
        ], highlights

        # Highlights for the dependency function stay inside this document.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 7,
                "method": "textDocument/documentHighlight",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, call + 1),
                },
            }
        )
        function_highlights = session.receive_until(
            lambda message: message.get("id") == 7
        )["result"]
        assert [entry["range"]["start"] for entry in function_highlights] == [
            lsp_position(source, call)
        ]

        # No symbol under the cursor produces a null result, not a guess.
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 8,
                "method": "textDocument/references",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, source.index("{\n")),
                    "context": {"includeDeclaration": True},
                },
            }
        )
        assert (
            session.receive_until(lambda message: message.get("id") == 8)[
                "result"
            ]
            is None
        )

        # An unsaved dependency overlay shifts the declaration; the queued
        # references request answers from the reanalyzed snapshot.
        dependency_uri = dependency_path.resolve().as_uri()
        overlay_source = "// shifted\n" + dependency_source
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": dependency_uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": overlay_source,
                    }
                },
            }
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 9,
                "method": "textDocument/references",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(source, call + 1),
                    "context": {"includeDeclaration": True},
                },
            }
        )
        overlay_references = session.receive_until(
            lambda message: message.get("id") == 9
        )["result"]
        overlay_declaration = overlay_source.index("twice")
        assert overlay_references[0] == {
            "uri": dependency_uri,
            "range": {
                "start": lsp_position(overlay_source, overlay_declaration),
                "end": lsp_position(
                    overlay_source, overlay_declaration + len("twice")
                ),
            },
        }, overlay_references
    finally:
        session.close()


def test_document_symbols(executable, root):
    source = (
        "namespace engine {\n"
        "class Sprite {\n"
        "  mut {\n"
        "    /* αβ */ int frames = 0;\n"
        "    int updates = 0;\n"
        "  }\n"
        "public:\n"
        "  Sprite(int frames) : frames(frames) {}\n"
        "  int count() { return this.frames; }\n"
        "};\n"
        "}\n"
        "enum class Mode : uint8_t { Idle, Busy, };\n"
        "using Ticks = uint64_t;\n"
        "uint64_t elapsed = uint64_t(0);\n"
        "int main() { return 0; }\n"
    )
    path = root / "document-symbols.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "documentSymbol": {
                                "hierarchicalDocumentSymbolSupport": True
                            }
                        }
                    }
                },
            }
        )
        capabilities = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]["capabilities"]
        assert capabilities["documentSymbolProvider"] is True
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

        def document_symbols(request_id):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/documentSymbol",
                    "params": {"textDocument": {"uri": uri}},
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        # Request immediately after didOpen: the request queues until the
        # document's first analysis publishes a snapshot.
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        outline = document_symbols(2)
        assert [(symbol["name"], symbol["kind"]) for symbol in outline] == [
            ("engine", 3),
            ("Mode", 10),
            ("Ticks", 5),
            ("elapsed", 13),
            ("main", 12),
        ], outline

        namespace = outline[0]
        namespace_start = source.index("namespace engine")
        assert namespace["range"]["start"] == lsp_position(
            source, namespace_start
        )
        assert namespace["range"]["end"] == lsp_position(
            source, source.index("}\nenum class") + 1
        )
        sprite = namespace["children"][0]
        assert (sprite["name"], sprite["kind"]) == ("Sprite", 5)
        sprite_start = source.index("class Sprite")
        sprite_end = source.index("};\n}\n") + len("};")
        assert sprite["range"] == {
            "start": lsp_position(source, sprite_start),
            "end": lsp_position(source, sprite_end),
        }
        name_offset = source.index("Sprite", sprite_start)
        assert sprite["selectionRange"] == {
            "start": lsp_position(source, name_offset),
            "end": lsp_position(source, name_offset + len("Sprite")),
        }
        assert [
            (child["name"], child["kind"]) for child in sprite["children"]
        ] == [
            ("frames", 8),
            ("updates", 8),
            ("Sprite", 9),
            ("count", 6),
        ], sprite["children"]
        # The member on the comment line converts to UTF-16 columns.
        frames = sprite["children"][0]
        frames_offset = source.index("frames = 0")
        assert frames["selectionRange"]["start"] == lsp_position(
            source, frames_offset
        )
        assert frames["detail"] == "mut int32_t frames"
        assert sprite["children"][1]["detail"] == "mut int32_t updates"

        mode = outline[1]
        assert [
            (child["name"], child["kind"]) for child in mode["children"]
        ] == [("Idle", 22), ("Busy", 22)]
        assert outline[4]["detail"].startswith("int"), outline[4]

        # Broken source still outlines the declarations the parser recovered.
        truncated = source + "class Later {\n"
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": truncated}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and message["params"]["diagnostics"]
        )
        recovered = document_symbols(3)
        assert [symbol["name"] for symbol in recovered][:5] == [
            "engine",
            "Mode",
            "Ticks",
            "elapsed",
            "main",
        ], recovered
    finally:
        session.close()


def test_flat_document_symbols(executable, root):
    source = (
        "class Widget { public: int size() { return 1; } };\n"
        "int main() { return 0; }\n"
    )
    path = root / "flat-document-symbols.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/documentSymbol",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        flat = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert [
            (
                symbol["name"],
                symbol["kind"],
                symbol.get("containerName"),
                symbol["location"]["uri"],
            )
            for symbol in flat
        ] == [
            ("Widget", 5, None, uri),
            ("size", 6, "Widget", uri),
            ("main", 12, None, uri),
        ], flat
    finally:
        session.close()


def test_rename_tooling(executable, root):
    source = (
        "int helper(int value) { return value; }\n"
        "int main() {\n"
        "  mut int count = 0;\n"
        "  count = helper(count);\n"
        "  int limit = 3;\n"
        "  auto snapshot = [count]() -> int { return count; };\n"
        "  return snapshot() - count + limit;\n"
        "}\n"
    )
    path = root / "rename-tooling.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "workspace": {"workspaceEdit": {"documentChanges": True}}
                    }
                },
            }
        )
        capabilities = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]["capabilities"]
        assert capabilities["renameProvider"] == {"prepareProvider": True}
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, source)

        declaration = source.index("count = 0")

        def prepare(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/prepareRename",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        def rename(request_id, offset, new_name):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/rename",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                        "newName": new_name,
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )

        preparation = prepare(2, declaration + 1)
        assert preparation == {
            "range": {
                "start": lsp_position(source, declaration),
                "end": lsp_position(source, declaration + len("count")),
            },
            "placeholder": "count",
        }, preparation

        # Renaming a function fails closed: references may exist outside the
        # snapshot. prepareRename reports the same position as non-renamable.
        helper_declaration = source.index("helper")
        assert prepare(3, helper_declaration + 1) is None
        failure = rename(4, helper_declaration + 1, "renamed")
        assert "function-local" in failure["error"]["message"], failure

        # Invalid, keyword, reserved, and colliding names are rejected.
        for request_id, bad_name, fragment in (
            (5, "not an identifier", "not a valid GTI identifier"),
            (6, "class", "not a valid GTI identifier"),
            (7, "mutable", "reserved C++ core keyword"),
            (8, "limit", "already used"),
            (9, "helper", "already used"),
        ):
            failure = rename(request_id, declaration + 1, bad_name)
            assert fragment in failure["error"]["message"], failure

        # A captured local renames together with its copy-snapshot capture.
        renamed = rename(10, declaration + 1, "total")
        changes = renamed["result"]["documentChanges"]
        assert len(changes) == 1, renamed
        assert changes[0]["textDocument"] == {"uri": uri, "version": 1}
        edited = source
        offsets = []
        for edit in changes[0]["edits"]:
            assert edit["newText"] == "total"
            start = edit["range"]["start"]
            line_offset = 0
            for _ in range(start["line"]):
                line_offset = source.index("\n", line_offset) + 1
            # The rename source is ASCII, so UTF-16 columns equal byte offsets.
            offsets.append(line_offset + start["character"])
        expected_offsets = [
            declaration,
            source.index("count = helper"),
            source.index("count)"),
            source.index("count]"),
            source.index("count; }"),
            source.index("count + limit"),
        ]
        assert offsets == expected_offsets, (offsets, expected_offsets)
        for offset in sorted(offsets, reverse=True):
            edited = edited[:offset] + "total" + edited[offset + len("count") :]
        assert "count" not in edited
        assert "[total]() -> int { return total; }" in edited
    finally:
        session.close()


def test_configuration_flag_inactive_tokens(executable, root):
    project = root / "configuration-lsp"
    source_path = project / "src/main.gti"
    source_path.parent.mkdir(parents=True)
    source = (
        "#define SOURCE_FLAG\n"
        "#if defined(ACTIVE)\n"
        "int active_branch() { return 0; }\n"
        "#ifdef NESTED\n"
        "int nested_active_branch() { return 2; }\n"
        "#endif\n"
        "#else\n"
        "int inactive_branch() { return 1; }\n"
        "#endif\n"
        "#undef SOURCE_FLAG\n"
        "int main() { return 0; }\n"
    )
    source_path.write_text(source, encoding="utf-8")
    manifest_path = project / "gti.toml"

    def write_manifest(defines):
        rendered = ", ".join(json.dumps(value) for value in defines)
        manifest_path.write_text(
            "manifest-version = 1\n\n"
            "[package]\n"
            'name = "configuration_lsp"\n'
            'version = "0.1.0"\n\n'
            "[targets.configuration_lsp]\n"
            'kind = "executable"\n'
            'root = "src/main.gti"\n\n'
            "[build]\n"
            f"defines = [{rendered}]\n",
            encoding="utf-8",
        )

    write_manifest(["ACTIVE", "NESTED"])
    uri = source_path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "workspace": {
                            "semanticTokens": {"refreshSupport": True}
                        }
                    }
                },
            }
        )
        initialized = session.receive_until(lambda message: message.get("id") == 1)
        legend = initialized["result"]["capabilities"][
            "semanticTokensProvider"
        ]["legend"]
        modifiers = legend["tokenModifiers"]
        inactive_mask = 1 << modifiers.index("inactiveCode")
        macro_type = legend["tokenTypes"].index("macro")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )

        def tokens(request_id):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/semanticTokens/full",
                    "params": {"textDocument": {"uri": uri}},
                }
            )
            return semantic_tokens_by_position(
                session.receive_until(
                    lambda message: message.get("id") == request_id
                )["result"]["data"]
            )

        active_position = lsp_position(source, source.index("active_branch"))
        nested_position = lsp_position(
            source, source.index("nested_active_branch")
        )
        inactive_position = lsp_position(source, source.index("inactive_branch"))
        define_directive_position = lsp_position(source, source.index("#define"))
        defined_operator_offset = source.index("defined")
        defined_operator_position = lsp_position(source, defined_operator_offset)
        active_flag_position = lsp_position(
            source, source.index("ACTIVE", defined_operator_offset)
        )
        nested_flag_position = lsp_position(source, source.index("NESTED"))
        source_flag_definition_position = lsp_position(
            source, source.index("SOURCE_FLAG")
        )
        source_flag_undef_position = lsp_position(
            source, source.rindex("SOURCE_FLAG")
        )

        def semantic_token_at(result, position):
            return result[(position["line"], position["character"])]

        def assert_macro(result, position, inactive_code):
            token = semantic_token_at(result, position)
            assert token["type"] == macro_type, token
            assert (
                bool(token["modifiers"] & inactive_mask) is inactive_code
            ), token

        initial = tokens(2)
        assert (
            define_directive_position["line"],
            define_directive_position["character"],
        ) not in initial
        assert (
            defined_operator_position["line"],
            defined_operator_position["character"],
        ) not in initial
        assert_macro(initial, source_flag_definition_position, False)
        assert_macro(initial, source_flag_undef_position, False)
        assert_macro(initial, active_flag_position, False)
        assert_macro(initial, nested_flag_position, False)
        assert not initial[(active_position["line"], active_position["character"])][
            "modifiers"
        ] & inactive_mask
        assert not initial[(nested_position["line"], nested_position["character"])][
            "modifiers"
        ] & inactive_mask
        assert initial[
            (inactive_position["line"], inactive_position["character"])
        ]["modifiers"] & inactive_mask

        write_manifest([])
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "workspace/didChangeWatchedFiles",
                "params": {
                    "changes": [
                        {"uri": manifest_path.resolve().as_uri(), "type": 2}
                    ]
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        toggled = tokens(3)
        assert (
            defined_operator_position["line"],
            defined_operator_position["character"],
        ) not in toggled
        assert_macro(toggled, source_flag_definition_position, False)
        assert_macro(toggled, source_flag_undef_position, False)
        assert_macro(toggled, active_flag_position, True)
        assert_macro(toggled, nested_flag_position, True)
        assert toggled[(active_position["line"], active_position["character"])][
            "modifiers"
        ] & inactive_mask
        assert toggled[(nested_position["line"], nested_position["character"])][
            "modifiers"
        ] & inactive_mask
        assert not toggled[
            (inactive_position["line"], inactive_position["character"])
        ]["modifiers"] & inactive_mask
    finally:
        session.close()


def test_restricted_arithmetic_operator_tooling(executable, root):
    source = (
        "class Number { mut int value = 0; public: "
        "Number(int initial) : value(initial) {} "
        "Number operator+(int other) { return Number(this.value + other); } "
        "void operator+=(int other) mut { this.value += other; } "
        "void operator--() mut { this.value--; } "
        "int get() { return this.value; }  public: Number() = default; };\n"
        "int main() { mut Number value = Number(1); "
        "mut Number sum = value + 2; sum += 3; --sum; return sum.get(); }\n"
    )
    path = root / "restricted-arithmetic-operators.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            }
                        }
                    }
                },
            }
        )
        initialization = session.receive_until(
            lambda message: message.get("id") == 1
        )["result"]
        token_types = initialization["capabilities"]["semanticTokensProvider"][
            "legend"
        ]["tokenTypes"]
        operator_type = token_types.index("operator")
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        publication = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        assert not has_error_diagnostics(publication["params"]), publication

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": uri}},
            }
        )
        token_data = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(token_data)
        for spelling in ("+", "+=", "--"):
            declaration = source.index(f"operator{spelling}") + len("operator")
            position = lsp_position(source, declaration)
            token = tokens[(position["line"], position["character"])]
            assert token["type"] == operator_type, (spelling, token)
            assert token["length"] == len(spelling), (spelling, token)

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/formatting",
                "params": {
                    "textDocument": {"uri": uri},
                    "options": {"tabSize": 2, "insertSpaces": True},
                },
            }
        )
        formatting = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        formatted = formatting[0]["newText"]
        assert "Number operator+(int other) {" in formatted, formatted
        assert "void operator+=(int other) mut {" in formatted, formatted
        assert "void operator--() mut {" in formatted, formatted

        invalid_source = (
            "class Exact { public: Exact operator+(int64_t other) { "
            "return Exact(); }  public: Exact() = default; };\n"
            "int main() { Exact value = Exact(); "
            "[[discard]] value + int32_t(1); return 0; }\n"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalid_source}],
                },
            }
        )
        diagnostics = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
        )["params"]["diagnostics"]
        diagnostic = next(
            item
            for item in diagnostics
            if item.get("code") == "GTI-S2022"
            and "No exact overload of operator+" in item.get("message", "")
        )
        use = invalid_source.index("+ int32_t")
        assert diagnostic["range"] == {
            "start": lsp_position(invalid_source, use),
            "end": lsp_position(invalid_source, use + 1),
        }, diagnostic
        assert diagnostic["data"]["phase"] == "semantics", diagnostic
        assert "implicit conversions" in diagnostic["data"]["hints"][0], diagnostic
        assert diagnostic["relatedInformation"], diagnostic
        assert "fixes" not in diagnostic["data"], diagnostic
        temporary_source = (
            "// 🙂\nclass Exact { public: "
            "bool operator==(Exact& other) { return true; } public: Exact() = default; };\n"
            "int main() { Exact value{}; "
            "if (value == Exact()) { return 1; } return 0; }\n"
        )
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": uri, "version": 3},
                "contentChanges": [{"text": temporary_source}],
            },
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )
        # A fresh temporary may bind to a read-only reference parameter of a
        # member operator for the duration of the call.
        assert not any(
            item.get("code") == "GTI-S2022"
            for item in publication["params"]["diagnostics"]
        ), publication
        assert not has_error_diagnostics(publication["params"]), publication
        mutable_source = temporary_source.replace(
            "operator==(Exact& other)", "operator==(mut Exact& other)"
        )
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": uri, "version": 4},
                "contentChanges": [{"text": mutable_source}],
            },
        })
        publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
        )
        diagnostic = next(
            item for item in publication["params"]["diagnostics"]
            if item.get("code") == "GTI-S2022"
        )
        temporary_source = mutable_source
        use = temporary_source.index("== Exact()")
        assert diagnostic["range"] == {
            "start": lsp_position(temporary_source, use),
            "end": lsp_position(temporary_source, use + 2),
        }, diagnostic
        assert any("is a temporary" in item["message"]
                   and "mutable reference" in item["message"]
                   for item in diagnostic["relatedInformation"]), diagnostic
        assert any("Mutable references require existing mutable places" in hint
                   for hint in diagnostic["data"]["hints"]), diagnostic
        assert not any("convert" in hint
                       for hint in diagnostic["data"]["hints"]), diagnostic
        assert "fixes" not in diagnostic["data"], diagnostic
    finally:
        session.close()


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit(
            "usage: lsp_smoke_test.py /path/to/gti_lsp "
            "[allocator-policy|atomic|mutex|constexpr-aggregate|"
            "expected-payload-range|constraint-provenance|function-contracts|interface-static|io|mutable-stored|owner-dependent-views|dependency-chain]"
        )

    if len(sys.argv) == 3:
        if sys.argv[2] == "interface-static":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-interface-static-") as root:
                test_interface_static_methods_tooling(
                    sys.argv[1], pathlib.Path(root)
                )
            print("GTI interface static method LSP test passed")
        elif sys.argv[2] == "allocator-policy":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-allocator-") as root:
                test_compiler_private_tooling_boundary(
                    sys.argv[1], pathlib.Path(root)
                )
            print("GTI allocator policy LSP test passed")
        elif sys.argv[2] == "atomic":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-atomic-") as root:
                test_atomic_tooling(sys.argv[1], pathlib.Path(root))
            print("GTI atomic LSP test passed")
        elif sys.argv[2] == "mutex":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-mutex-") as root:
                test_mutex_tooling(sys.argv[1], pathlib.Path(root))
            print("GTI mutex LSP test passed")
        elif sys.argv[2] == "expected-payload-range":
            with tempfile.TemporaryDirectory(
                prefix="gti-lsp-expected-range-"
            ) as root:
                test_expected_payload_range_tooling(
                    sys.argv[1], pathlib.Path(root)
                )
            print("GTI Expected payload range LSP test passed")
        elif sys.argv[2] == "constexpr-aggregate":
            with tempfile.TemporaryDirectory(
                prefix="gti-lsp-constexpr-"
            ) as directory:
                test_constexpr_aggregate_tooling(
                    sys.argv[1], pathlib.Path(directory)
                )
            print("GTI constexpr aggregate LSP test passed")
        elif sys.argv[2] == "owner-dependent-views":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-owner-view-") as root:
                test_owner_dependent_span_tooling(sys.argv[1], pathlib.Path(root))
                test_constructor_text_storage_tooling(sys.argv[1], pathlib.Path(root))
            print("GTI owner-dependent view LSP test passed")
        elif sys.argv[2] == "mutable-stored":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-mut-stored-") as root:
                test_mutable_stored_dependency_tooling(
                    sys.argv[1], pathlib.Path(root)
                )
            print("GTI mutable stored dependency LSP test passed")
        elif sys.argv[2] == "constraint-provenance":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-constraints-") as root:
                test_constraint_failure_provenance(sys.argv[1], pathlib.Path(root))
            print("GTI constraint provenance LSP test passed")
        elif sys.argv[2] == "function-contracts":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-contracts-") as root:
                test_function_contract_diagnostics(sys.argv[1], pathlib.Path(root))
            print("GTI function contract LSP test passed")
        elif sys.argv[2] == "dependency-chain":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-chain-") as root:
                test_dependency_chain_reanalysis_count(
                    sys.argv[1], pathlib.Path(root)
                )
            with tempfile.TemporaryDirectory(prefix="gti-lsp-pool-") as root:
                test_analysis_pool_runs_one_analysis_per_document(
                    sys.argv[1], pathlib.Path(root)
                )
            with tempfile.TemporaryDirectory(prefix="gti-lsp-cancel-") as root:
                test_newer_edit_cancels_running_analysis(
                    sys.argv[1], pathlib.Path(root)
                )
            with tempfile.TemporaryDirectory(prefix="gti-lsp-proofs-") as root:
                test_preamble_concept_proofs_across_snapshots(
                    sys.argv[1], pathlib.Path(root)
                )
            with tempfile.TemporaryDirectory(prefix="gti-lsp-open-") as root:
                test_opening_unchanged_dependencies_keeps_dependants(
                    sys.argv[1], pathlib.Path(root)
                )
            print("GTI dependency chain reanalysis LSP test passed")
        elif sys.argv[2] == "io":
            with tempfile.TemporaryDirectory(prefix="gti-lsp-io-") as root:
                test_io_tooling_boundary(sys.argv[1], pathlib.Path(root))
            print("GTI I/O LSP test passed")
        else:
            raise SystemExit(f"unknown focused LSP test: {sys.argv[2]}")
        return

    expected_version = (
        pathlib.Path(__file__).resolve().parent.parent / "VERSION"
    ).read_text(encoding="utf-8").strip()
    version = subprocess.run(
        [sys.argv[1], "--version"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
        text=True,
        timeout=5,
    )
    assert version.returncode == 0, version.stderr
    assert version.stdout.strip() == f"gti_lsp {expected_version}"
    invalid_profile = subprocess.run(
        [sys.argv[1], "--execution-profile", "parallel"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
        text=True,
        timeout=5,
    )
    assert invalid_profile.returncode == 64
    assert "must be single-threaded or concurrent" in invalid_profile.stderr
    test_protocol_input_validation(sys.argv[1])

    directory = tempfile.TemporaryDirectory(prefix="gti-lsp-test-")
    root = pathlib.Path(directory.name)
    test_canonical_document_identity(sys.argv[1], root)
    test_watched_dependency_reanalysis(sys.argv[1], root)
    test_worker_survives_failed_analysis(sys.argv[1], root)
    test_pending_semantic_request_cancellation(sys.argv[1], root)
    test_edits_keep_diagnostics_until_replaced(sys.argv[1], root)
    test_dependency_reanalysis_refreshes_tokens_only_when_changed(
        sys.argv[1], root
    )
    test_update_debounce_coalesces_edits(sys.argv[1], root)
    test_raw_pointer_audit_runs_in_background(sys.argv[1], root)
    test_raw_pointer_audit_waits_for_quiet_or_save(sys.argv[1], root)
    test_editor_hir_scope_follows_open_file(sys.argv[1], root)
    test_instance_reuse_across_snapshots(sys.argv[1], root)
    test_preamble_across_snapshots(sys.argv[1], root)
    test_semantic_hover(sys.argv[1], root)
    test_init_statement_tooling(sys.argv[1], root)
    test_class_scoped_type_alias_tooling(sys.argv[1], root)
    test_documentation_hover(sys.argv[1], root)
    test_documentation_completion_and_signature_help(sys.argv[1], root)
    test_consuming_methods(sys.argv[1], root)
    test_callable_contract_hover(sys.argv[1], root)
    test_requires_tooling(sys.argv[1], root)
    test_constructor_local_generic_tooling(sys.argv[1], root)
    test_copy_constructible_carrier_provenance_tooling(sys.argv[1], root)
    test_defaulted_lifecycle_tooling(sys.argv[1], root)
    test_constexpr_aggregate_tooling(sys.argv[1], root)
    test_contextual_array_hover(sys.argv[1], root)
    test_semantic_definition(sys.argv[1], root)
    test_exact_qualified_specialization_tooling(sys.argv[1], root)
    test_semantic_completion_and_parameter_tokens(sys.argv[1], root)
    test_io_tooling_boundary(sys.argv[1], root)
    test_compiler_private_tooling_boundary(sys.argv[1], root)
    test_atomic_tooling(sys.argv[1], root)
    test_mutex_tooling(sys.argv[1], root)
    test_standalone_managed_thread_profile(sys.argv[1], root)
    test_managed_thread_tooling(sys.argv[1], root)
    test_diagnostic_capability_negotiation(sys.argv[1], root)
    test_missing_standard_library_include_code_action(sys.argv[1], root)
    test_missing_standard_library_include_code_action(
        sys.argv[1], root, "println", None, "std/format",
        '// 🙂\nint main() { std::println("line {}", 2); return 0; }\n',
    )
    for symbol in ("deque", "queue", "set", "unordered_set"):
        test_missing_standard_library_include_code_action(
            sys.argv[1], root, symbol, "int", f"std/{symbol}"
        )
    for symbol in ("parse_errc", "chars_format", "from_chars_result"):
        test_missing_standard_library_include_code_action(
            sys.argv[1], root, symbol, None, "std/charconv"
        )
    test_missing_standard_library_include_code_action(
        sys.argv[1], root, "print_errc", None, "std/format"
    )
    for symbol in ("function", "move_only_function"):
        test_missing_standard_library_include_code_action(
            sys.argv[1], root, symbol, "void()", "std/functional"
        )
    test_current_language_diagnostics(sys.argv[1], root)
    test_recursive_layout_diagnostic(sys.argv[1], root)
    test_expected_propagation_tooling(sys.argv[1], root)
    test_static_assertion_tooling(sys.argv[1], root)
    test_concrete_generic_diagnostics(sys.argv[1], root)
    test_constraint_failure_provenance(sys.argv[1], root)
    test_function_contract_diagnostics(sys.argv[1], root)
    test_constructor_ownership_diagnostic(sys.argv[1], root)
    test_expected_success_ownership_diagnostic(sys.argv[1], root)
    test_read_only_receiver_diagnostic(sys.argv[1], root)
    test_unique_ptr_null_state_tooling(sys.argv[1], root)
    test_global_borrow_return_diagnostics(sys.argv[1], root)
    test_cpp_reserved_identifier_diagnostic(sys.argv[1], root)
    test_contextual_signed_integer_diagnostic(sys.argv[1], root)
    test_layout_query_tooling(sys.argv[1], root)
    test_restricted_arithmetic_operator_tooling(sys.argv[1], root)
    test_native_record_tooling(sys.argv[1], root)
    test_native_callback_tooling(sys.argv[1], root)
    test_integer_arithmetic_tooling(sys.argv[1], root)
    test_owned_move_capture_tooling(sys.argv[1], root)
    test_pack_fold_tooling(sys.argv[1], root)
    test_diagnostic_code_actions(sys.argv[1], root)
    test_advisory_diagnostics_and_actions(sys.argv[1], root)
    test_references_and_highlights(sys.argv[1], root)
    test_document_symbols(sys.argv[1], root)
    test_flat_document_symbols(sys.argv[1], root)
    test_rename_tooling(sys.argv[1], root)
    test_signature_help_tooling(sys.argv[1], root)
    test_mutable_temporary_receiver_tooling(sys.argv[1], root)
    test_ephemeral_carrier_receiver_tooling(sys.argv[1], root)
    test_range_loan_tooling(sys.argv[1], root)
    test_expected_payload_range_tooling(sys.argv[1], root)
    test_mutable_stored_dependency_tooling(sys.argv[1], root)
    test_owner_dependent_span_tooling(sys.argv[1], root)
    test_constructor_text_storage_tooling(sys.argv[1], root)
    test_temporary_argument_borrow_tooling(sys.argv[1], root)
    test_configuration_flag_inactive_tokens(sys.argv[1], root)
    library_source = (
        (
            'export module library;\n'
            'export T identity<T>(T value) { return value; }\n'
            'export int dependency_value = "bad";\n'
        )
    )
    library_path = root / "library.gti"
    library_path.write_text(library_source, encoding="utf-8")
    uri = (root / "lsp-smoke.gti").as_uri()
    stress_uri = (root / "lsp-stress.gti").as_uri()
    source = (
        'import "library.gti";\n'
        "import std.array;\n"
        "import std.memory;\n"
        '#if target.os == "never"\n'
        "int inactive() { return missing_name; }\n"
        '#error "inactive target"\n'
        "#endif\n"
        "using EntityId=uint64_t;\n"
        "constexpr uint64_t compile_extent = uint64_t(2 + 2);\n"
        "namespace engine { namespace graphics { void render() {} } }\n"
        "namespace gfx = engine::graphics;\n"
        'extern "C" { int32_t native_close(int32_t descriptor); }\n'
        "void raw_write(uint8_t* writable, const uint8_t* readable) { "
        "unsafe { uint8_t* alias = &writable[0]; *alias = readable[0]; } }\n"
        "enum class Stage : uint8_t { Boot, Running = 4, };\n"
        "class Box<T> { T value; public: Box(T value) : value(value) {} "
        "T& get() { return this.value; } };\n"
        "class StaticArray<T, uint64_t N> { T values[N] = {}; public: StaticArray() = default; "
        "uint64_t size() { return N; } };\n"
        "class FormattingProbe<T> { public: // Generic iterator access.\n"
        "Box<T> begin(); };\n"
        "class ReadOnlyArrayReceiver { mut int slots[1] = {0}; public: "
        "void write() { slots[0] = 1; } };\n"
        "struct Pixel { public: mut int x; Pixel(int x) : x(x) {} "
        "void reset() mut { this.x = 0; } "
        "~Pixel() { this.reset(); } private: int y = 0; };\n"
        "class Handle { mut Pixel pixel = Pixel(1); mut int value = 0; public: Handle() = default; "
        "Pixel& operator->() { return this.pixel; } "
        "mut Pixel& operator->() mut { return this.pixel; } "
        "int& operator*() { return this.value; } "
        "mut int& operator*() mut { return this.value; } "
        "int& operator[](uint64_t index) { return this.value; } "
        "mut int& operator[](uint64_t index) mut { return this.value; } "
        "bool operator==(nullptr_t other) { return false; } "
        "bool operator!=(nullptr_t other) { return true; } "
        "uint64_t operator()(uint64_t value) { return value; } "
        "int self_identifier() { int self = 1; return self; } "
        "operator bool() { return true; } };\n"
        "struct Shade { int value = 0; Shade(int value) : value(value) {} "
        "Shade(bool reset) {} };\n"
        "int inspect_pixel(Pixel& pixel) { return pixel.x; }\n"
        "expected<int, int> calculate(bool fail) { "
        "if (fail) { return unexpected(1); } return 2; }\n"
        "uint64_t overloaded(uint64_t value) { return value; }\n"
        "float overloaded(float value) { return value; }\n"
        "T constrained<std::numeric T>(T value) { return value; }\n"
        "int incomplete(bool value) { if (value) { return 1; } }\n"
        "void consume<Args...>(Args... values) {}\n"
        "void relay<Args...>(Args... values) { consume(values...); }\n"
        'int main() { std::print("\U0001F642"); gfx::render(); '
        "Stage stage = Stage::Boot; "
        "switch (stage) { case Stage::Boot: break; default: break; } "
        "char marker = 'G'; "
        'mut std::string_view read_only_text = "gti"; '
        "read_only_text[0] = 'G'; "
        "EntityId entity_id = EntityId(1); "
        "Box<int> box = Box<int>(identity(1)); "
        "Box<int> direct_box{identity(1)}; "
        "StaticArray<int, 4> fixed = StaticArray<int, 4>(); "
        "uint64_t fixed_size = fixed.size(); "
        "std::array<int, 3> standard_array = std::array<int, 3>(); "
        "uint64_t standard_size = standard_array.size(); "
        "int& box_value = box.get(); "
        "int bits = ((identity(0b1) << 0x3) | 0x2) ^ 0b1; "
        "int remainder = bits % 3; int inverted = ~bits; "
        "auto inferred_count = identity(1); "
        'std::string_view invalid_constraint = constrained("text"); '
        "mut auto changing_count = inferred_count; changing_count += 1; "
        "changing_count *= 2; changing_count >>= 1; "
        "auto add_offset = [fixed_size](uint64_t value) -> uint64_t { "
        "return fixed_size + value; }; "
        "uint64_t lambda_value = add_offset(uint64_t(1)); "
        "mut Pixel pixel = Pixel(identity<int>(1)); pixel.reset(); "
        "mut Handle handle = Handle(); handle->reset(); *handle = 1; "
        "uint64_t invoked = handle(uint64_t(1)); "
        "handle[uint64_t(0)] += 1; bool present = handle != nullptr; "
        "int selected_value = present ? 1 : 2; "
        "if (handle && present || false) { *handle += 1; } "
        "mut std::unique_ptr<Pixel> owner = std::make_unique<Pixel>(1); "
        "std::unique_ptr<Pixel> moved = std::move(owner); "
        "auto copied_owner = moved; "
        "int borrowed = inspect_pixel(*moved); int moved_value = owner->x; "
        "uint64_t exact = overloaded(uint64_t(1)); overloaded(true); "
        'Shade invalid_shade = Shade("bad"); '
        "mut int buffer[1 + 2] = {1, 2, 3}; buffer[1] += 2; "
        "int invalid_array = buffer[3]; uint64_t buffer_size = buffer.size(); "
        "mut int iterations = 0; while (iterations < 2) { iterations++; "
        "if (iterations == 1) { continue; } break; } "
        "mut int post_test = 0; do { post_test++; } while (post_test < 1); "
        "[[discard]] identity(1); calculate(false); int hello = identity(1); "
        "hello = 2; int8_t small = 1; uint8_t byte = 255; return 0; } "
        "// entry point\n"
    )
    recovery_source = "".join(
        f"int stable_{index} = {index};\n" for index in range(2500)
    ) + (
        "int broken = 1\n"
        "int main() { break; int fixed = 1; fixed = 2; return 0; }\n"
    )
    requests = [
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "capabilities": {
                    "textDocument": {
                        "publishDiagnostics": {
                            "relatedInformation": True,
                            "dataSupport": True,
                        }
                    }
                }
            },
        },
        {"jsonrpc": "2.0", "method": "initialized", "params": {}},
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": uri,
                    "languageId": "gti",
                    "version": 1,
                    "text": source,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 2,
            "method": "textDocument/semanticTokens/full",
            "params": {"textDocument": {"uri": uri}},
        },
        {
            "jsonrpc": "2.0",
            "id": 3,
            "method": "textDocument/formatting",
            "params": {
                "textDocument": {"uri": uri},
                "options": {"tabSize": 4, "insertSpaces": True},
            },
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": stress_uri,
                    "languageId": "gti",
                    "version": 1,
                    "text": "int main() { return 0; }\n",
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": stress_uri, "version": 2},
                "contentChanges": [{"text": recovery_source}],
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 5,
            "method": "textDocument/formatting",
            "params": {
                "textDocument": {"uri": stress_uri},
                "options": {"tabSize": 4, "insertSpaces": True},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 6,
            "method": "textDocument/semanticTokens/full",
            "params": {"textDocument": {"uri": stress_uri}},
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didSave",
            "params": {"textDocument": {"uri": stress_uri}},
        },
        {"jsonrpc": "2.0", "id": 4, "method": "shutdown", "params": None},
        {"jsonrpc": "2.0", "method": "exit", "params": None},
    ]

    # Await replies before shutdown, as an interactive client does. Shutdown
    # cancels pending work; it is not a request to finish diagnostic analysis.
    # Reading each response also avoids bidirectional pipe backpressure when
    # the recovery fixture's formatting response exceeds the pipe capacity.
    session = LspSession(sys.argv[1])
    messages = []
    try:
        for request in requests:
            session.send(request)
            if "id" in request:
                def collect(message):
                    messages.append(message)
                    return message.get("id") == request["id"]

                session.receive_until(collect, timeout=30)
        session.process.wait(timeout=5)
        assert session.process.returncode == 0
    finally:
        if session.process.poll() is None:
            session.process.kill()
            session.process.wait()
    by_id = {message.get("id"): message for message in messages if "id" in message}
    initialization = by_id[1]["result"]["capabilities"]
    assert "semanticTokensProvider" in initialization
    assert initialization["documentFormattingProvider"] is True
    assert initialization["hoverProvider"] is True
    assert by_id[1]["result"]["serverInfo"]["version"] == expected_version

    legend = initialization["semanticTokensProvider"]["legend"]
    assert legend["tokenTypes"] == [
        "keyword",
        "type",
        "typeParameter",
        "namespace",
        "class",
        "function",
        "method",
        "variable",
        "parameter",
        "property",
        "string",
        "number",
        "operator",
        "macro",
        "decorator",
        "comment",
        "enumMember",
        "struct",
        "enum",
    ]
    assert legend["tokenModifiers"] == [
        "declaration",
        "definition",
        "readonly",
        "defaultLibrary",
        "functionScope",
        "static",
        "inactiveCode",
    ]

    publications = [
        message["params"]
        for message in messages
        if message.get("method") == "textDocument/publishDiagnostics"
    ]
    initial_publications = [
        params
        for params in publications
        if params["uri"] == uri and params.get("version") == 1
    ]
    assert len(initial_publications) == 1
    initial_publication = initial_publications[0]
    diagnostics = initial_publication["diagnostics"]
    assert len(diagnostics) == 11, diagnostics
    missing_return = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2031"
    )
    missing_return_start = source.index("incomplete")
    assert missing_return["range"] == {
        "start": lsp_position(source, missing_return_start),
        "end": lsp_position(
            source, missing_return_start + len("incomplete")
        ),
    }
    assert "can reach the end" in missing_return["message"]
    immutable = next(
        diagnostic
        for diagnostic in diagnostics
        if "immutable binding" in diagnostic["message"]
    )
    assert immutable["severity"] == 1
    assert immutable["source"] == "gti"
    assert immutable["code"] == "GTI-S2002"
    immutable_start = source.index("hello = 2")
    assert immutable["range"] == {
        "start": lsp_position(source, immutable_start),
        "end": lsp_position(source, immutable_start + len("hello")),
    }
    assert immutable["relatedInformation"][0]["location"]["uri"] == uri
    assert "Binding declared here" in immutable["relatedInformation"][0]["message"]
    receiver_mutation = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2002"
        and "no trailing 'mut' receiver qualifier" in diagnostic["message"]
    )
    receiver_field = source.index("slots[0]")
    assert receiver_mutation["range"] == {
        "start": lsp_position(source, receiver_field),
        "end": lsp_position(source, receiver_field + len("slots")),
    }
    assert "trailing 'mut'" in receiver_mutation["message"]
    assert "read-only by default" in receiver_mutation["relatedInformation"][0][
        "message"
    ]
    assert "declared mutable" in receiver_mutation["relatedInformation"][1][
        "message"
    ]
    assert any(
        "Function return value must be used" in diagnostic["message"]
        for diagnostic in diagnostics
    )
    overload = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2012"
        and "overloaded" in diagnostic["message"]
    )
    assert "exactly matches argument types (bool)" in overload["message"]
    assert len(overload["relatedInformation"]) == 2
    assert all(
        "Candidate:" in related["message"]
        for related in overload["relatedInformation"]
    )
    constructor_overload = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2012"
        and "constructor of 'Shade'" in diagnostic["message"]
    )
    assert "argument types (std::string_view)" in constructor_overload["message"]
    assert len(constructor_overload["relatedInformation"]) == 2
    assert all(
        "Candidate: Shade(" in related["message"]
        for related in constructor_overload["relatedInformation"]
    )
    array_bounds = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2016"
    )
    assert "valid range [0, 3)" in array_bounds["message"]
    invalid_index = source.index(
        "buffer[3]", source.index("invalid_array")
    ) + len("buffer[")
    assert array_bounds["range"] == {
        "start": lsp_position(source, invalid_index),
        "end": lsp_position(source, invalid_index + 1),
    }
    string_view_mutation = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2035"
        and "character access is read-only" in diagnostic["message"]
    )
    string_view_bracket = source.index("[", source.index("read_only_text[0]"))
    assert string_view_mutation["range"] == {
        "start": lsp_position(source, string_view_bracket),
        "end": lsp_position(source, string_view_bracket + 1),
    }
    assert not any(
        "missing_name" in diagnostic["message"] for diagnostic in diagnostics
    )
    moved_owner = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2018"
    )
    assert "has already been moved" in moved_owner["message"]
    moved_owner_start = source.index("owner->x")
    assert moved_owner["range"] == {
        "start": lsp_position(source, moved_owner_start),
        "end": lsp_position(source, moved_owner_start + len("owner")),
    }
    inferred_copy = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2003"
        and "inferred binding 'copied_owner'" in diagnostic["message"]
    )
    inferred_copy_start = source.index(
        "moved;", source.index("auto copied_owner")
    )
    assert inferred_copy["range"] == {
        "start": lsp_position(source, inferred_copy_start),
        "end": lsp_position(source, inferred_copy_start + len("moved")),
    }
    assert "std::move(owner)" in inferred_copy["message"]
    constraint_diagnostic = next(
        diagnostic
        for diagnostic in diagnostics
        if diagnostic["code"] == "GTI-S2029"
        and "std::numeric" in diagnostic["message"]
    )
    constraint_call = source.index("constrained(\"text\")")
    constraint_argument = source.index('"text"', constraint_call)
    assert constraint_diagnostic["range"] == {
        "start": lsp_position(source, constraint_argument),
        "end": lsp_position(source, constraint_argument + len('"text"')),
    }
    constraint_name = source.index("numeric", source.index("std::numeric T"))
    assert constraint_diagnostic["relatedInformation"][0]["location"]["range"] == {
        "start": lsp_position(source, constraint_name),
        "end": lsp_position(source, constraint_name + len("numeric")),
    }

    library_uri = library_path.resolve().as_uri()
    dependency_publication = next(
        params
        for params in publications
        if params["uri"] == library_uri and params["diagnostics"]
    )
    dependency_diagnostic = dependency_publication["diagnostics"][0]
    assert dependency_diagnostic["code"] == "GTI-S2003"
    dependency_start = library_source.index('"bad"')
    assert dependency_diagnostic["range"] == {
        "start": lsp_position(library_source, dependency_start),
        "end": lsp_position(library_source, dependency_start + len('"bad"')),
    }

    recovered_publications = [
        params
        for params in publications
        if params["uri"] == stress_uri and params.get("version") == 2
    ]
    # The parse fix is available before semantic checks finish. Both
    # publications describe version 2 and retain the same compiler repair.
    assert len(recovered_publications) == 2, recovered_publications
    early, recovered_publication = recovered_publications
    assert {d["code"] for d in early["diagnostics"]} == {"GTI-P0001"}, early
    recovered_codes = {
        diagnostic["code"] for diagnostic in recovered_publication["diagnostics"]
    }
    assert {"GTI-P0001", "GTI-S2002", "GTI-S2010"}.issubset(recovered_codes)
    recovered_parse = next(
        diagnostic
        for diagnostic in recovered_publication["diagnostics"]
        if diagnostic["code"] == "GTI-P0001"
    )
    assert recovered_parse["data"]["fixes"][0]["replacement"] == ";"
    assert recovered_parse in early["diagnostics"], (recovered_parse, early)

    token_data = by_id[2]["result"]["data"]
    assert token_data and len(token_data) % 5 == 0
    assert token_data[:4] == [0, 0, len("import"), 0]
    assert {2, 4, 8, 9, 12, 13, 14, 15, 16}.issubset(
        set(token_data[3::5])
    )
    assert any(modifier != 0 for modifier in token_data[4::5])

    token_types_by_position = {}
    token_modifiers_by_position = {}
    line = 0
    character = 0
    for index in range(0, len(token_data), 5):
        delta_line, delta_start, _, token_type, _ = token_data[index : index + 5]
        if delta_line:
            line += delta_line
            character = delta_start
        else:
            character += delta_start
        token_types_by_position[(line, character)] = token_type
        token_modifiers_by_position[(line, character)] = token_data[index + 4]
    for keyword in (
        "switch",
        "case",
        "default",
        "do",
        "continue",
        "break",
        "unsafe",
        "constexpr",
    ):
        suffix = {"do": " {", "continue": ";", "break": ";"}.get(keyword, "")
        position = lsp_position(source, source.index(keyword + suffix))
        assert token_types_by_position[(position["line"], position["character"])] == 0
    extern_keyword = lsp_position(source, source.index("extern"))
    assert token_types_by_position[
        (extern_keyword["line"], extern_keyword["character"])
    ] == 0
    const_keyword = lsp_position(source, source.index("const uint8_t*"))
    assert token_types_by_position[
        (const_keyword["line"], const_keyword["character"])
    ] == 0
    pointer_declarator = source.index("*", source.index("raw_write"))
    pointer_declarator_position = lsp_position(source, pointer_declarator)
    assert token_types_by_position[
        (
            pointer_declarator_position["line"],
            pointer_declarator_position["character"],
        )
    ] == 12
    address_of = lsp_position(source, source.index("&writable"))
    assert token_types_by_position[
        (address_of["line"], address_of["character"])
    ] == 12
    dereference = lsp_position(source, source.index("*alias ="))
    assert token_types_by_position[
        (dereference["line"], dereference["character"])
    ] == 12
    extern_language = lsp_position(source, source.index('"C"'))
    assert token_types_by_position[
        (extern_language["line"], extern_language["character"])
    ] == 10
    extern_function = lsp_position(source, source.index("native_close"))
    extern_function_key = (
        extern_function["line"],
        extern_function["character"],
    )
    assert token_types_by_position[extern_function_key] == 5
    assert token_modifiers_by_position[extern_function_key] & 1
    extern_parameter = lsp_position(source, source.index("descriptor"))
    extern_parameter_key = (
        extern_parameter["line"],
        extern_parameter["character"],
    )
    assert token_types_by_position[extern_parameter_key] == 8
    assert token_modifiers_by_position[extern_parameter_key] & 1
    error_directive = lsp_position(source, source.index("#error"))
    assert token_types_by_position[
        (error_directive["line"], error_directive["character"])
    ] == 13
    include_directive = lsp_position(source, source.index("import"))
    assert token_types_by_position[
        (include_directive["line"], include_directive["character"])
    ] == 0
    syntax_owned_offsets = (
        source.index("this.value"),
        source.index("false", source.index("operator==(nullptr_t")),
        source.index("true", source.index("operator!=(nullptr_t")),
        source.index("nullptr", source.index("handle != nullptr")),
    )
    for offset in syntax_owned_offsets:
        position = lsp_position(source, offset)
        assert (
            position["line"],
            position["character"],
        ) not in token_types_by_position
    self_identifier = source.index("self", source.index("int self = 1"))
    self_position = lsp_position(source, self_identifier)
    self_token = token_types_by_position[
        (self_position["line"], self_position["character"])
    ]
    assert self_token == 7, self_token
    for spelling in ("&&", "||"):
        offset = source.index(spelling, source.index("if (handle"))
        position = lsp_position(source, offset)
        assert token_types_by_position[(position["line"], position["character"])] == 12
    compound_start = source.index("changing_count *= 2")
    for spelling in ("*=", ">>="):
        offset = source.index(spelling, compound_start)
        position = lsp_position(source, offset)
        assert token_types_by_position[(position["line"], position["character"])] == 12
    conditional_start = source.index("present ? 1 : 2")
    for spelling in ("?", ":"):
        offset = source.index(spelling, conditional_start)
        position = lsp_position(source, offset)
        assert token_types_by_position[(position["line"], position["character"])] == 12
    alias_name = source.index("EntityId", source.index("using EntityId"))
    alias_name_position = lsp_position(source, alias_name)
    assert token_types_by_position[
        (alias_name_position["line"], alias_name_position["character"])
    ] == 1
    assert token_modifiers_by_position[
        (alias_name_position["line"], alias_name_position["character"])
    ] & 3
    enum_type = source.index("Stage", source.index("enum class Stage"))
    enum_type_position = lsp_position(source, enum_type)
    enum_type_token = token_types_by_position[
        (enum_type_position["line"], enum_type_position["character"])
    ]
    assert enum_type_token == 18, enum_type_token
    enum_value = source.index("Boot", source.index("enum class Stage"))
    enum_value_position = lsp_position(source, enum_value)
    assert token_types_by_position[
        (enum_value_position["line"], enum_value_position["character"])
    ] == 16
    assert token_modifiers_by_position[
        (enum_value_position["line"], enum_value_position["character"])
    ] & 7 == 7
    enum_reference = source.index("Boot", source.index("Stage stage"))
    enum_reference_position = lsp_position(source, enum_reference)
    assert token_types_by_position[
        (enum_reference_position["line"], enum_reference_position["character"])
    ] == 16
    type_parameter = source.index("T", source.index("class Box<T>"))
    type_parameter_position = lsp_position(source, type_parameter)
    assert token_types_by_position[
        (type_parameter_position["line"], type_parameter_position["character"])
    ] == 2
    value_parameter = source.index("N", source.index("uint64_t N"))
    value_parameter_position = lsp_position(source, value_parameter)
    assert token_types_by_position[
        (value_parameter_position["line"], value_parameter_position["character"])
    ] == 8
    assert token_modifiers_by_position[
        (value_parameter_position["line"], value_parameter_position["character"])
    ] & 4
    constraint = source.index("std::numeric T")
    constraint_namespace_position = lsp_position(source, constraint)
    constraint_namespace_key = (
        constraint_namespace_position["line"],
        constraint_namespace_position["character"],
    )
    if constraint_namespace_key in token_types_by_position:
        assert token_types_by_position[constraint_namespace_key] == 3
        assert token_modifiers_by_position[constraint_namespace_key] & 8
    constraint_name_position = lsp_position(source, constraint + len("std::"))
    constraint_name_key = (
        constraint_name_position["line"],
        constraint_name_position["character"],
    )
    if constraint_name_key in token_types_by_position:
        assert token_types_by_position[constraint_name_key] == 1
        assert token_modifiers_by_position[constraint_name_key] & 8
    constrained_type_parameter_position = lsp_position(
        source, constraint + len("std::numeric ")
    )
    assert token_types_by_position[
        (
            constrained_type_parameter_position["line"],
            constrained_type_parameter_position["character"],
        )
    ] == 2
    direct_box_type = source.index("Box<int> direct_box")
    direct_box_type_position = lsp_position(source, direct_box_type)
    assert token_types_by_position[
        (direct_box_type_position["line"], direct_box_type_position["character"])
    ] == 4
    direct_box_name_position = lsp_position(
        source, direct_box_type + len("Box<int> ")
    )
    assert token_types_by_position[
        (direct_box_name_position["line"], direct_box_name_position["character"])
    ] == 7
    standard_include = source.index("std.array")
    standard_include_position = lsp_position(source, standard_include)
    assert token_types_by_position[
        (standard_include_position["line"], standard_include_position["character"])
    ] == 3
    assert token_modifiers_by_position[
        (standard_include_position["line"], standard_include_position["character"])
    ] & 8
    symbolic_extent = source.index("N]", source.index("T values[N]"))
    symbolic_extent_position = lsp_position(source, symbolic_extent)
    assert token_types_by_position[
        (symbolic_extent_position["line"], symbolic_extent_position["character"])
    ] == 8
    array_binding = source.index("buffer[3]")
    array_binding_position = lsp_position(source, array_binding)
    assert token_types_by_position[
        (array_binding_position["line"], array_binding_position["character"])
    ] == 7
    constructor_field = source.index("value(value)")
    constructor_field_position = lsp_position(source, constructor_field)
    assert token_types_by_position[
        (constructor_field_position["line"], constructor_field_position["character"])
    ] == 9
    destructor_name = source.index("Pixel", source.index("~Pixel"))
    destructor_name_position = lsp_position(source, destructor_name)
    assert token_types_by_position[
        (destructor_name_position["line"], destructor_name_position["character"])
    ] == 6
    unique_type = source.index("unique_ptr")
    unique_type_position = lsp_position(source, unique_type)
    assert token_types_by_position[
        (unique_type_position["line"], unique_type_position["character"])
    ] == 4
    make_unique = source.index("make_unique")
    make_unique_position = lsp_position(source, make_unique)
    assert token_types_by_position[
        (make_unique_position["line"], make_unique_position["character"])
    ] == 5
    assert token_modifiers_by_position[
        (make_unique_position["line"], make_unique_position["character"])
    ] & 8
    arrow = source.index("->", source.index("moved_value"))
    arrow_position = lsp_position(source, arrow)
    assert token_types_by_position[
        (arrow_position["line"], arrow_position["character"])
    ] == 12
    arrow_member_position = lsp_position(source, arrow + len("->"))
    assert token_types_by_position[
        (arrow_member_position["line"], arrow_member_position["character"])
    ] == 9
    operator_keyword = source.index("operator->")
    operator_keyword_position = lsp_position(source, operator_keyword)
    assert token_types_by_position[
        (operator_keyword_position["line"], operator_keyword_position["character"])
    ] == 0
    operator_symbol_position = lsp_position(source, operator_keyword + len("operator"))
    assert token_types_by_position[
        (operator_symbol_position["line"], operator_symbol_position["character"])
    ] == 12
    nullptr_type = source.index("nullptr_t")
    nullptr_type_position = lsp_position(source, nullptr_type)
    assert token_types_by_position[
        (nullptr_type_position["line"], nullptr_type_position["character"])
    ] == 1
    pack_type = source.index("Args...")
    pack_type_position = lsp_position(source, pack_type)
    assert token_types_by_position[
        (pack_type_position["line"], pack_type_position["character"])
    ] == 2
    pack_operator_position = lsp_position(source, pack_type + len("Args"))
    assert token_types_by_position[
        (pack_operator_position["line"], pack_operator_position["character"])
    ] == 12
    pack_expansion = source.index("values...", source.index("void relay"))
    pack_expansion_position = lsp_position(source, pack_expansion)
    assert token_types_by_position[
        (pack_expansion_position["line"], pack_expansion_position["character"])
    ] == 8
    inferred_auto = source.index("auto inferred_count")
    inferred_auto_position = lsp_position(source, inferred_auto)
    assert token_types_by_position[
        (inferred_auto_position["line"], inferred_auto_position["character"])
    ] == 1
    inferred_binding = inferred_auto + len("auto ")
    inferred_binding_position = lsp_position(source, inferred_binding)
    assert token_types_by_position[
        (inferred_binding_position["line"], inferred_binding_position["character"])
    ] == 7
    assert token_modifiers_by_position[
        (inferred_binding_position["line"], inferred_binding_position["character"])
    ] & 5 == 5
    mutable_auto = source.index("auto changing_count")
    mutable_binding = mutable_auto + len("auto ")
    mutable_binding_position = lsp_position(source, mutable_binding)
    assert token_types_by_position[
        (mutable_binding_position["line"], mutable_binding_position["character"])
    ] == 7
    assert token_modifiers_by_position[
        (mutable_binding_position["line"], mutable_binding_position["character"])
    ] & 1
    assert not (
        token_modifiers_by_position[
            (mutable_binding_position["line"], mutable_binding_position["character"])
        ]
        & 4
    )
    auto_type = source.index("auto add_offset")
    auto_type_position = lsp_position(source, auto_type)
    assert token_types_by_position[
        (auto_type_position["line"], auto_type_position["character"])
    ] == 1
    lambda_capture = source.index("fixed_size]", source.index("auto add_offset"))
    lambda_capture_position = lsp_position(source, lambda_capture)
    assert token_types_by_position[
        (lambda_capture_position["line"], lambda_capture_position["character"])
    ] == 7
    assert token_modifiers_by_position[
        (lambda_capture_position["line"], lambda_capture_position["character"])
    ] & 4
    character_type = source.index("char marker")
    character_type_position = lsp_position(source, character_type)
    assert token_types_by_position[
        (character_type_position["line"], character_type_position["character"])
    ] == 1
    character_literal = source.index("'G'")
    character_literal_position = lsp_position(source, character_literal)
    assert token_types_by_position[
        (
            character_literal_position["line"],
            character_literal_position["character"],
        )
    ] == 10

    formatting_edits = by_id[3]["result"]
    assert len(formatting_edits) == 1
    formatted = formatting_edits[0]["newText"]
    assert "namespace engine {\n    namespace graphics" in formatted
    assert "class Box<T> {" in formatted
    assert "T& get() {" in formatted
    assert "Box<int> box = Box<int>(identity(1));" in formatted
    assert "class StaticArray<T, uint64_t N> {" in formatted
    assert "// Generic iterator access.\n    Box<T> begin();" in formatted
    assert "import std.array;" in formatted
    assert "using EntityId = uint64_t;" in formatted
    assert (
        "    switch (stage) {\n"
        "    case Stage::Boot:\n"
        "        break;\n"
        "    default:\n"
        "        break;\n"
        "    }" in formatted
    )
    assert "char marker = 'G';" in formatted
    assert (
        "void raw_write(uint8_t* writable, const uint8_t* readable) {"
        in formatted
    )
    assert "uint8_t* alias = &writable[0];" in formatted
    assert "*alias = readable[0];" in formatted
    assert "T values[N] = {};" in formatted
    assert "StaticArray<int, 4> fixed = StaticArray<int, 4>();" in formatted
    assert "Box<int> direct_box{identity(1)};" in formatted
    assert "std::array<int, 3> standard_array = std::array<int, 3>();" in formatted
    assert "int& box_value = box.get();" in formatted
    assert "identity<int>(1)" in formatted
    assert "T constrained<std::numeric T>(T value) {" in formatted
    assert "int bits = ((identity(0b1) << 0x3) | 0x2) ^ 0b1;" in formatted
    assert "int remainder = bits % 3;" in formatted
    assert "int inverted = ~bits;" in formatted
    assert "auto inferred_count = identity(1);" in formatted
    assert 'std::string_view invalid_constraint = constrained("text");' in formatted
    assert "mut auto changing_count = inferred_count;" in formatted
    assert "changing_count += 1;" in formatted
    assert (
        "auto add_offset = [fixed_size](uint64_t value) -> uint64_t {" in formatted
    )
    assert "while (iterations < 2) {\n        iterations++;" in formatted
    assert "            continue;\n        }\n        break;" in formatted
    assert "expected<int, int> calculate(bool fail) {" in formatted
    assert "uint64_t exact = overloaded(uint64_t(1));" in formatted
    assert "mut int buffer[1 + 2] = {1, 2, 3};" in formatted
    assert "int inspect_pixel(Pixel& pixel) {" in formatted
    assert "mut std::unique_ptr<Pixel> owner = std::make_unique<Pixel>(1);" in formatted
    assert "auto copied_owner = moved;" in formatted
    assert "int moved_value = owner->x;" in formatted
    assert "int invalid_array = buffer[3];" in formatted
    assert "uint64_t buffer_size = buffer.size();" in formatted
    assert "struct Pixel {\npublic:\n    mut int x;\n    Pixel(int x) : x(x) {}" in formatted
    assert "void reset() mut {\n        this.x = 0;\n    }" in formatted
    assert "~Pixel() {\n        this.reset();\n    }\nprivate:" in formatted
    assert "mut Pixel& operator->() mut {" in formatted
    assert "mut int& operator*() mut {" in formatted
    assert "mut int& operator[](uint64_t index) mut {" in formatted
    assert "uint64_t operator()(uint64_t value) {" in formatted
    assert "operator bool() {" in formatted
    assert "void relay<Args...>(Args... values) {" in formatted
    assert "consume(values...);" in formatted
    assert "handle[uint64_t(0)] += 1;" in formatted
    assert "uint64_t invoked = handle(uint64_t(1));" in formatted
    assert "        return unexpected(1);" in formatted
    assert "std::print(" in formatted
    assert "int8_t small = 1;" in formatted
    assert "uint8_t byte = 255;" in formatted
    assert formatted.endswith("// entry point\n")
    responsive_format_index = next(
        index for index, message in enumerate(messages) if message.get("id") == 5
    )
    recovered_diagnostics_index = next(
        index
        for index, message in enumerate(messages)
        if message.get("method") == "textDocument/publishDiagnostics"
        and message["params"]["uri"] == stress_uri
        and message["params"].get("version") == 2
    )
    assert responsive_format_index < recovered_diagnostics_index
    assert by_id[6]["result"]["data"]
    assert by_id[4]["result"] is None

    test_unsaved_dependency_reanalysis(sys.argv[1], root)
    test_dependency_chain_reanalysis_count(sys.argv[1], root)
    test_analysis_pool_runs_one_analysis_per_document(sys.argv[1], root)
    test_newer_edit_cancels_running_analysis(sys.argv[1], root)
    test_preamble_concept_proofs_across_snapshots(sys.argv[1], root)
    test_opening_unchanged_dependencies_keeps_dependants(sys.argv[1], root)
    test_duplicate_dependency_diagnostics_keep_include_context(sys.argv[1], root)
    test_direct_dependency_visibility(sys.argv[1], root)
    test_missing_include_and_format_config(sys.argv[1], root)
    test_inheritance_tooling(sys.argv[1], root)
    test_interface_static_methods_tooling(sys.argv[1], root)
    test_parser_depth_and_formatter_token_boundaries(sys.argv[1], root)


def test_mutable_temporary_receiver_tooling(executable, root):
    invalid_source = (
        "class Probe {\n"
        "public:\n"
        "  Probe() : value(0) {}\n"
        "  virtual void reset() mut {}\n"
        "  mut int& expose() mut { return this.value; }\n"
        "  int inspect() { return 1; }\n"
        "  int inspect() mut { return 2; }\n"
        "private:\n"
        "  mut int value;\n"
        "};\n"
        "int main() {\n"
        "  Probe probe = Probe();\n"
        "  probe.reset();\n"
        "  [[discard]] Probe().expose();\n"
        "  return 0;\n"
        "}\n"
    )
    valid_source = (
        "class Probe {\n"
        "public:\n"
        "  Probe() {}\n"
        "  virtual void reset() mut {}\n"
        "  int inspect() { return 1; }\n"
        "  int inspect() mut { return 2; }\n"
        "};\n"
        "int main() {\n"
        "  Probe probe = Probe();\n"
        "  std::move(probe).reset();\n"
        "  Probe().reset();\n"
        "  return Probe().inspect();\n"
        "}\n"
    )
    path = root / "mutable-temporary-receiver.gti"
    path.write_text(invalid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": invalid_source,
                    }
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        diagnostics = invalid["params"]["diagnostics"]
        # Virtual calls on owned temporaries are supported, but this named
        # read-only receiver still cannot call a mutating method.
        assert any(item.get("code") == "GTI-S2000" and
                   "requires a mutable receiver" in item.get("message", "")
                   for item in diagnostics), diagnostics
        # A checked reference still cannot escape a fresh temporary owner.
        errors = [item for item in diagnostics if item.get("code") == "GTI-S2081"]
        assert len(errors) == 1 and "reference" in errors[0]["message"], diagnostics
        offset = invalid_source.index("Probe().expose()") + len("Probe().expose(")
        assert errors[0]["range"] == {
            "start": lsp_position(invalid_source, offset),
            "end": lsp_position(invalid_source, offset + 1),
        }, errors

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and not has_error_diagnostics(message["params"])
        )

        inspect = valid_source.index("inspect", valid_source.index("int main"))
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(valid_source, inspect + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert hover and "inspect() mut" in json.dumps(hover), hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/signatureHelp",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(
                        valid_source, inspect + len("inspect(")
                    ),
                },
            }
        )
        signature = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert signature and signature["signatures"][0]["label"].endswith(
            "inspect() mut"
        ), signature
    finally:
        session.close()


def test_ephemeral_carrier_receiver_tooling(executable, root):
    declarations = """\
// Service calls use the compiler's stored-borrow contract.
class Resource {
  mut int value = 0;
public:
  int add(int amount) mut { this.value += amount; return this.value; }
  int read() { return this.value; }
 public: Resource() = default; };
class Service {
  mut Resource& resource;
public:
  Service(mut Resource& source) : resource(source) {}
  int update(int amount) mut { return this.resource.add(amount); }
  Resource& borrow() { return this.resource; }
};
class Client {
  mut Resource resource{};
public:
  Service auth() mut { return Service(this.resource); }
  int read() { return this.resource.read(); }
 public: Client() = default; };
"""
    valid = declarations + "int main() { mut Client api{}; return api.auth().update(1); }\n"
    escaping = declarations + "int main() { /* 🌱 */ mut Client api{}; [[discard]] api.auth().borrow(); return 0; }\n"
    conflicting = declarations + "int main() { mut Client api{}; return api.auth().update(api.read()); }\n"
    incomplete = declarations + "int main() { mut Client api{}; return api.auth().update( }\n"
    path = root / "ephemeral-carrier-receiver.gti"
    path.write_text(valid, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                      "params": {"capabilities": {"textDocument": {
                          "publishDiagnostics": {"relatedInformation": True}}}}})
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        for version, text in enumerate((valid, escaping, conflicting, incomplete, valid), 1):
            if version == 1:
                method = "textDocument/didOpen"
                params = {"textDocument": {"uri": uri, "languageId": "gti",
                                            "version": version, "text": text}}
            else:
                method = "textDocument/didChange"
                params = {"textDocument": {"uri": uri, "version": version},
                          "contentChanges": [{"text": text}]}
            session.send({"jsonrpc": "2.0", "method": method, "params": params})
            published = session.receive_until(
                lambda message: message.get("method") == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == uri
                and message["params"].get("version") == version
            )["params"]
            diagnostics = published["diagnostics"]
            if text == valid:
                assert not has_error_diagnostics(published), diagnostics
            elif text == escaping:
                errors = [item for item in diagnostics if item.get("code") == "GTI-S2081"]
                assert errors and "borrowed" in errors[0]["message"], diagnostics
                assert errors[0].get("relatedInformation"), errors
                offset = text.index("api.auth().borrow()") + len("api.auth().borrow(")
                assert errors[0]["range"] == {
                    "start": lsp_position(text, offset),
                    "end": lsp_position(text, offset + 1),
                }, errors
            elif text == conflicting:
                assert any(item.get("code") == "GTI-S2017" for item in diagnostics), diagnostics
            else:
                assert has_error_diagnostics(published), diagnostics
        offset = valid.index("update(1)")
        session.send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
                      "params": {"textDocument": {"uri": uri},
                                 "position": lsp_position(valid, offset + 1)}})
        hover = session.receive_until(lambda message: message.get("id") == 2)["result"]
        assert hover and "update(int32_t amount) mut" in json.dumps(hover), hover
    finally:
        session.close()


def test_range_loan_tooling(executable, root):
    invalid_source = (
        "int main() {\n"
        "  int values[2] = {1, 2};\n"
        "  for (mut auto& value : values) { value = 3; }\n"
        "  return 0;\n"
        "}\n"
    )
    valid_source = (
        "int main() {\n"
        "  mut int values[2] = {1, 2};\n"
        "  for (mut auto& value : values) { value += 1; }\n"
        "  return values[0] + values[1] - 5;\n"
        "}\n"
    )
    incomplete_source = (
        "int main() {\n"
        "  mut int values[2] = {1, 2};\n"
        "  for (mut auto& value : values\n"
        "}\n"
    )
    path = root / "range-loan.gti"
    path.write_text(invalid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": invalid_source,
                    }
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        diagnostics = invalid["params"]["diagnostics"]
        mutable_contract = next(
            item for item in diagnostics if item.get("code") == "GTI-S2083"
        )
        binding = invalid_source.index(
            "value", invalid_source.index("for (mut auto& value")
        )
        assert mutable_contract["range"]["start"] == lsp_position(
            invalid_source, binding
        ), mutable_contract
        assert "mutable owner" in mutable_contract["message"], mutable_contract

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and not has_error_diagnostics(message["params"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": incomplete_source}],
                },
            }
        )
        incomplete = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
        )
        incomplete_diagnostics = incomplete["params"]["diagnostics"]
        assert incomplete_diagnostics, incomplete
        assert not any(
            item.get("code") == "GTI-S2083" for item in incomplete_diagnostics
        ), incomplete_diagnostics
    finally:
        session.close()


def test_expected_payload_range_tooling(executable, root):
    invalid_source = (
        "import std.string;\n"
        "expected<std::string, int32_t> make_text() {\n"
        '  return std::string("ab");\n'
        "}\n"
        "int main() {\n"
        "  mut auto text = make_text();\n"
        "  for (auto& byte : text.value()) { text = make_text(); }\n"
        "  return 0;\n"
        "}\n"
    )
    valid_source = (
        "import std.string;\n"
        "expected<std::string, int32_t> make_text() {\n"
        '  return std::string("ab");\n'
        "}\n"
        "int main() {\n"
        "  mut auto text = make_text();\n"
        "  mut int32_t count = 0;\n"
        "  for (auto& byte : text.value()) { count += 1; }\n"
        "  return count - 2;\n"
        "}\n"
    )
    path = root / "expected-payload-range.gti"
    path.write_text(invalid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": invalid_source,
                    }
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        diagnostics = invalid["params"]["diagnostics"]
        conflict = next(
            item for item in diagnostics if item.get("code") == "GTI-S2017"
        )
        assignment = invalid_source.index(
            "text = make_text", invalid_source.index("for (")
        )
        assert conflict["range"]["start"] == lsp_position(
            invalid_source, assignment
        ), conflict

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_mutable_stored_dependency_tooling(executable, root):
    valid_source = (
        "class MutView {\n"
        "  mut int32_t& referent;\n"
        "public:\n"
        "  MutView(mut int32_t& source) : referent(source) {}\n"
        "  mut int32_t& get() mut { return this.referent; }\n"
        "};\n"
        "MutView relay(MutView view) { return std::move(view); }\n"
        "int main() {\n"
        "  mut int32_t owner = 1;\n"
        "  {\n"
        "    mut MutView first = MutView(owner);\n"
        "    mut MutView moved = relay(std::move(first));\n"
        "    mut int32_t& slot = moved.get();\n"
        "    slot = 2;\n"
        "  }\n"
        "  owner += 1;\n"
        "  return owner - 3;\n"
        "}\n"
    )
    nested_source = valid_source.replace(
        "MutView relay(MutView view) { return std::move(view); }\n",
        "class Nested {\n"
        "  MutView view;\n"
        "public:\n"
        "  Nested(MutView source) : view(std::move(source)) {}\n"
        "};\n"
        "MutView relay(MutView view) { return std::move(view); }\n",
    )
    invalid_source = nested_source.replace(
        "  MutView view;\n", "  MutView view;\n  MutView second;\n")
    repaired_source = invalid_source.replace(
        "Nested(MutView source) : view(std::move(source)) {}",
        "Nested(MutView source, MutView other) "
        ": view(std::move(source)), second(std::move(other)) {}")
    path = root / "mutable-stored-dependency.gti"
    path.write_text(valid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "publishDiagnostics": {"dataSupport": True}
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, valid_source)

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": nested_source}],
                },
            }
        )
        nested_publication = session.receive_until(
            lambda message: message.get("method") == "textDocument/publishDiagnostics"
            and message["params"].get("uri") == uri
            and message["params"].get("version") == 2)["params"]
        assert not has_error_diagnostics(nested_publication), nested_publication
        session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                      "params": {"textDocument": {"uri": uri, "version": 3},
                                 "contentChanges": [{"text": invalid_source}]}})
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and any(
                item.get("code") == "GTI-S2045"
                for item in message["params"]["diagnostics"]
            )
        )["params"]
        nested = next(
            item
            for item in invalid["diagnostics"]
            if item.get("code") == "GTI-S2045"
            and item.get("message") == (
                "Every constructor of a composed borrowed value must bind "
                "each borrowed field directly from an exact reference or "
                "carrier parameter."
            )
        )
        assert nested["data"]["phase"] == "semantics", nested
        nested_line = invalid_source.splitlines().index(
            "  Nested(MutView source) : view(std::move(source)) {}")
        assert nested["range"] == {
            "start": {"line": nested_line, "character": 2},
            "end": {"line": nested_line, "character": 8},
        }, nested

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": repaired_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
            and not has_error_diagnostics(message["params"])
        )
    finally:
        session.close()


def test_owner_dependent_span_tooling(executable, root):
    valid_source = (
        "import std.vector;\n"
        "import std.span;\n"
        "int main() {\n"
        "  mut std::vector<int32_t> values = std::vector<int32_t>({1, 2});\n"
        "  {\n"
        "    std::span<int32_t> view = values.as_span();\n"
        "    int32_t first = view.front();\n"
        "  }\n"
        "  values.push_back(3);\n"
        "  return 0;\n"
        "}\n"
    )
    invalidated_source = valid_source.replace("  {\n", "").replace(
        "  }\n  values.push_back(3);", "  values.push_back(3);"
    ).replace("  return 0;", "  return view.empty() ? 0 : 1;")
    escaped_source = (
        "import std.vector;\n"
        "import std.span;\n"
        "std::span<int32_t> escape() {\n"
        "  mut std::vector<int32_t> values = std::vector<int32_t>({1, 2});\n"
        "  return values.as_span();\n"
        "}\n"
    )
    valid_text_source = (
        "import std.string;\n"
        "std::string_view relay(std::string_view view) { return view; }\n"
        "int main() {\n"
        "  mut std::string text = std::string(\"abc\");\n"
        "  {\n"
        "    std::string_view view = text.view();\n"
        "    std::string_view copied = relay(view);\n"
        "    uint64_t size = copied.size();\n"
        "  }\n"
        "  text.push_back('d');\n"
        "  return 0;\n"
        "}\n"
    )
    invalidated_text_source = valid_text_source.replace("  {\n", "").replace(
        "  }\n  text.push_back('d');", "  text.push_back('d');"
    ).replace("  return 0;", "  return copied.empty() ? 0 : 1;")
    escaped_text_source = (
        "import std.string;\n"
        "std::string_view escape() {\n"
        "  mut std::string text = std::string(\"abc\");\n"
        "  return text.view();\n"
        "}\n"
    )
    path = root / "owner-dependent-span.gti"
    path.write_text(valid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "capabilities": {
                        "textDocument": {
                            "hover": {"contentFormat": ["markdown"]},
                            "publishDiagnostics": {
                                "relatedInformation": True,
                                "dataSupport": True,
                            },
                        }
                    }
                },
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        open_document(session, uri, valid_source)

        as_span = valid_source.index("as_span")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(valid_source, as_span + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 2)[
            "result"
        ]
        assert hover and "checked read-only view" in hover["contents"]["value"], hover

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": invalidated_source}],
                },
            }
        )
        invalidated = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and any(
                diagnostic.get("code") == "GTI-S2017"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        diagnostic = next(
            item
            for item in invalidated["diagnostics"]
            if item.get("code") == "GTI-S2017"
        )
        # MIR anchors the conflict at the mutated receiver.
        mutation = invalidated_source.index("values.push_back")
        assert diagnostic["range"] == {
            "start": lsp_position(invalidated_source, mutation),
            "end": lsp_position(invalidated_source, mutation + len("values")),
        }, diagnostic
        assert diagnostic["data"]["phase"] == "semantics", diagnostic
        assert diagnostic["data"]["hints"] == [
            "Finish using the borrowed value before changing or moving its "
            "owner, or perform the owner operation before creating the borrow. "
            "Choose an order that preserves the intended effects."
        ], diagnostic
        assert any(
            related["message"].startswith("Retained borrow originates here.")
            for related in diagnostic["relatedInformation"]
        ), diagnostic
        assert any(
            related["message"] == "The borrowed value is used later here."
            and related["location"]["uri"] == uri
            and related["location"]["range"]["start"]
            == lsp_position(invalidated_source, invalidated_source.index("return "))
            for related in diagnostic["relatedInformation"]
        ), diagnostic

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 3},
                    "contentChanges": [{"text": escaped_source}],
                },
            }
        )
        escaped = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 3
            and any(
                diagnostic.get("code") in ("GTI-S2127", "GTI-S2017")
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        if os.environ.get("GTI_NATIVE_BORROW_CHECK") == "1":
            check_escape(escaped, escaped_source, "values.as_span()", "values")
        else:
            # RFC 0004: no input supplies the result, so it is implicitly
            # 'static'; MIR reports the local escape at the returned value.
            returned = escaped_source.index(")", escaped_source.index("as_span"))
            assert any(
                "implicitly 'static'" in item["message"]
                and item["range"]["start"] == lsp_position(escaped_source, returned)
                for item in escaped["diagnostics"]
                if item.get("code") == "GTI-S2127"
            ), escaped

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 4},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 4
            and not has_error_diagnostics(message["params"])
        )

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 5},
                    "contentChanges": [{"text": valid_text_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 5
            and not has_error_diagnostics(message["params"])
        )

        view_call = valid_text_source.index("text.view") + len("text.")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": uri},
                    "position": lsp_position(valid_text_source, view_call),
                },
            }
        )
        text_hover = session.receive_until(
            lambda message: message.get("id") == 3
        )["result"]
        assert text_hover and "tied to this string" in text_hover["contents"][
            "value"
        ], text_hover

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 6},
                    "contentChanges": [{"text": invalidated_text_source}],
                },
            }
        )
        invalidated_text = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 6
            and any(
                diagnostic.get("code") == "GTI-S2017"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        assert any(
            related["message"].startswith("Retained borrow originates here.")
            for diagnostic in invalidated_text["diagnostics"]
            if diagnostic.get("code") == "GTI-S2017"
            for related in diagnostic.get("relatedInformation", [])
        ), invalidated_text

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 7},
                    "contentChanges": [{"text": escaped_text_source}],
                },
            }
        )
        escaped_text = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 7
            and any(
                diagnostic.get("code") == "GTI-S2045"
                for diagnostic in message["params"]["diagnostics"]
            )
        )["params"]
        assert any(
            "dynamic std::string_view cannot escape" in item["message"]
            for item in escaped_text["diagnostics"]
            if item.get("code") == "GTI-S2045"
        ), escaped_text

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 8},
                    "contentChanges": [{"text": valid_text_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 8
            and not has_error_diagnostics(message["params"])
        )
        field_source = '''import std.string;
class Token {
  mut std::string _token{"secret"};
public:
  std::string_view view() { /*😀*/ return _token.view(); }
  void clear() mut { _token.clear(); }
  Token() = default; };
int main() {
  mut Token token{};
  auto text = token.view();
  return int(text.size());
}
'''
        for version, text, code in (
            (9, field_source, None),
            (10, field_source.replace("return _token.view()", "return this._token.view()"), None),
            (11, field_source.replace("return int(text.size());", "token.clear(); return int(text.size());"), "GTI-S2017"),
            (12, field_source.replace("return _token.view();", 'std::string _token{"local"}; return _token.view();'), "GTI-S2045"),
            (13, field_source.replace("return _token.view();", "return _token.;"), "GTI-P0001"),
            (14, field_source, None),
        ):
            session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                          "params": {"textDocument": {"uri": uri, "version": version},
                                     "contentChanges": [{"text": text}]}})
            published = session.receive_until(lambda message:
                message.get("method") == "textDocument/publishDiagnostics"
                and message["params"].get("uri") == uri
                and message["params"].get("version") == version)["params"]
            if code is None:
                assert not has_error_diagnostics(published), published
            else:
                assert any(item.get("code") == code
                           for item in published["diagnostics"]), published
    finally:
        session.close()


def test_constructor_text_storage_tooling(executable, root):
    # The local store is valid. Changing the owner while the constructed
    # label is still borrowed is diagnosed at the mutation by MIR.
    source = '''import std.string;
struct Label {
  std::string_view text;
  Label(std::string_view input) : text(input) {}
};
void store(std::string_view dynamic) { Label label{dynamic}; }
void call() { mut std::string owned = std::string("x"); /*😀*/ Label label{owned.view()}; owned.clear(); store(label.text); }
'''
    path = root / "constructor-text-storage.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()
    session = LspSession(executable)
    try:
        session.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                      "params": {"capabilities": {"textDocument": {
                          "publishDiagnostics": {"relatedInformation": True}}}}})
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
                      "params": {"textDocument": {"uri": uri, "languageId": "gti",
                                                  "version": 1, "text": source}}})
        published = session.receive_until(lambda message:
            message.get("method") == "textDocument/publishDiagnostics"
            and message["params"].get("uri") == uri
            and message["params"].get("version") == 1)["params"]
        diagnostic = next(item for item in published["diagnostics"]
                          if item.get("code") == "GTI-S2017")
        assert diagnostic["range"]["start"] == lsp_position(source, source.index("owned.clear")), diagnostic
        assert "reference borrowed from it may still be live" in diagnostic["message"], diagnostic
        related = diagnostic.get("relatedInformation", [])
        assert any("Retained borrow originates here" in item["message"]
                   and item["location"]["uri"] == uri for item in related), diagnostic
        assert any("borrowed value is used later" in item["message"]
                   for item in related), diagnostic
        fixed = source.replace("owned.clear(); store(label.text);",
                               "store(label.text); owned.clear();")
        session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                      "params": {"textDocument": {"uri": uri, "version": 2},
                                 "contentChanges": [{"text": fixed}]}})
        corrected = session.receive_until(lambda message:
            message.get("method") == "textDocument/publishDiagnostics"
            and message["params"].get("uri") == uri
            and message["params"].get("version") == 2)["params"]
        assert not has_error_diagnostics(corrected), corrected
    finally:
        session.close()


def test_temporary_argument_borrow_tooling(executable, root):
    # A moved local may bind a read-only reference as a full-expression
    # temporary, but never a mutable one.
    invalid_source = (
        "class Report {\n"
        "public:\n"
        "  Report() {}\n"
        "};\n"
        "int inspect(mut Report& report) { return 1; }\n"
        "int choose(Report& report) { return 1; }\n"
        "int choose(Report report) { return 2; }\n"
        "int main() {\n"
        "  mut Report report = Report();\n"
        "  return inspect(std::move(report));\n"
        "}\n"
    )
    valid_source = (
        "class Report {\n"
        "public:\n"
        "  Report() {}\n"
        "};\n"
        "int inspect(Report& report) { return 1; }\n"
        "int choose(Report& report) { return 1; }\n"
        "int choose(Report report) { return 2; }\n"
        "int main() {\n"
        "  int observed = inspect(Report());\n"
        "  return observed + choose(Report());\n"
        "}\n"
    )
    path = root / "temporary-argument-borrow.gti"
    path.write_text(invalid_source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        session.receive_until(lambda message: message.get("id") == 1)
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": invalid_source,
                    }
                },
            }
        )
        invalid = session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
        )
        diagnostics = invalid["params"]["diagnostics"]
        assert any(item.get("code") == "GTI-S2017" for item in diagnostics), diagnostics

        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": uri, "version": 2},
                    "contentChanges": [{"text": valid_source}],
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 2
            and not has_error_diagnostics(message["params"])
        )

        def help_at(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/signatureHelp",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(valid_source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        inspect_call = valid_source.index("inspect(Report", valid_source.index("main"))
        borrowed = help_at(2, inspect_call + len("inspect("))
        assert borrowed and borrowed["signatures"][0]["label"] == (
            "int32_t inspect(Report& report)"
        ), borrowed

        choose_call = valid_source.index("choose(Report", valid_source.index("main"))
        owning = help_at(3, choose_call + len("choose("))
        assert owning and owning["signatures"][0]["label"] == (
            "int32_t choose(Report report)"
        ), owning
    finally:
        session.close()


def test_signature_help_tooling(executable, root):
    source = (
        "class Box {\n"
        "public:\n"
        "  Box(int width, int height = 4) {}\n"
        "};\n"
        "int inner(int value) { return value; }\n"
        "int combine(int left, int right = 2) { return left + right; }\n"
        "int main() {\n"
        '  std::print("\U0001F642"); int total = combine(1);\n'
        "  int nested_total = combine(1, inner(2));\n"
        "  Box box = Box(3);\n"
        "  return total + nested_total;\n"
        "}\n"
    )
    path = root / "signature-help.gti"
    path.write_text(source, encoding="utf-8")
    uri = path.resolve().as_uri()

    session = LspSession(executable)
    try:
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"capabilities": {}},
            }
        )
        initialized = session.receive_until(lambda message: message.get("id") == 1)
        capabilities = initialized["result"]["capabilities"]
        assert capabilities["signatureHelpProvider"]["triggerCharacters"] == [
            "(",
            ",",
        ]
        session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": uri,
                        "languageId": "gti",
                        "version": 1,
                        "text": source,
                    }
                },
            }
        )
        session.receive_until(
            lambda message: message.get("method")
            == "textDocument/publishDiagnostics"
            and message["params"]["uri"] == uri
            and message["params"].get("version") == 1
            and not has_error_diagnostics(message["params"])
        )

        def help_at(request_id, offset):
            session.send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "method": "textDocument/signatureHelp",
                    "params": {
                        "textDocument": {"uri": uri},
                        "position": lsp_position(source, offset),
                    },
                }
            )
            return session.receive_until(
                lambda message: message.get("id") == request_id
            )["result"]

        # The compiler-selected overload with the active argument derived
        # from recorded separators; the emoji forces UTF-16 conversion.
        call = source.index("combine(1")
        first_argument = help_at(2, call + len("combine("))
        assert first_argument == {
            "signatures": [
                {
                    "label": (
                        "int32_t combine(int32_t left, "
                        "int32_t right = <default>)"
                    ),
                    "parameters": [
                        {"label": "int32_t left"},
                        {"label": "int32_t right = <default>"},
                    ],
                }
            ],
            "activeSignature": 0,
            "activeParameter": 0,
        }
        second_argument = help_at(3, source.index("inner(2)") - 1)
        assert second_argument["activeParameter"] == 1

        # The innermost call wins for a nested argument position.
        nested = help_at(4, source.index("inner(2)") + len("inner("))
        assert nested["signatures"][0]["label"] == "int32_t inner(int32_t value)"
        assert nested["activeParameter"] == 0

        # Constructor calls use the compiler-selected constructor.
        construction = help_at(5, source.index("Box(3") + len("Box("))
        assert construction["signatures"][0]["label"] == (
            "Box(int32_t width, int32_t height = <default>)"
        )
        assert construction["signatures"][0]["parameters"][1] == {
            "label": "int32_t height = <default>"
        }

        # Outside any argument list there is no signature to offer.
        assert help_at(7, source.index("int main")) is None
    finally:
        session.close()


if __name__ == "__main__":
    main()
