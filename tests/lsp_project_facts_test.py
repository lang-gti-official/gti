#!/usr/bin/env python3

"""Project/package graph integration tests for gti_lsp (T-LSP-04)."""

import json
import os
import pathlib
import sys
import tempfile

from lsp_smoke_test import LspSession, lsp_position, semantic_tokens_by_position


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def initialize(session, watched_files=False, initialization_options=None,
               related_information=False):
    workspace = {}
    if watched_files:
        workspace["didChangeWatchedFiles"] = {"dynamicRegistration": True}
    params = {"capabilities": {"workspace": workspace}}
    if related_information:
        params["capabilities"]["textDocument"] = {
            "publishDiagnostics": {"relatedInformation": True}
        }
    if initialization_options is not None:
        params["initializationOptions"] = initialization_options
    session.send(
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": params,
        }
    )
    initialized = session.receive_until(lambda message: message.get("id") == 1)
    session.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
    if watched_files:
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
        ], watchers
        assert len(watchers) == 5, watchers
        installed_map = pathlib.Path(watchers[4]["globPattern"])
        assert installed_map.is_absolute() and installed_map.name == "module-map.json", watchers
        session.send(
            {
                "jsonrpc": "2.0",
                "id": registration["id"],
                "result": None,
            }
        )
    return initialized


def open_document(session, path, source, version=1):
    uri = path.resolve().as_uri()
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
    return uri


def diagnostics_for(session, uri, version=None, predicate=None):
    def matches(message):
        if message.get("method") != "textDocument/publishDiagnostics":
            return False
        params = message.get("params", {})
        if params.get("uri") != uri:
            return False
        if version is not None and params.get("version") != version:
            return False
        return predicate is None or predicate(params.get("diagnostics", []))

    return session.receive_until(matches)["params"]["diagnostics"]


def audited_diagnostics(session, uri, version=None, audit=True):
    """Diagnostics once the background raw-pointer audit of `version` has
    published. With the audit enabled a version publishes twice: the edit-path
    result, then the audit's additions. Sessions set GTI_LSP_AUDIT_QUIET_MS=0 so
    the second publication follows at once."""
    diagnostics = diagnostics_for(session, uri, version)
    if audit:
        diagnostics = diagnostics_for(session, uri, version)
    return diagnostics


AUDIT_TEST_ENVIRONMENT = dict(os.environ, GTI_LSP_AUDIT_QUIET_MS="0")


def completion_labels(session, request_id, uri, source):
    offset = source.index("counter.") + len("counter.")
    session.send(
        {
            "jsonrpc": "2.0",
            "id": request_id,
            "method": "textDocument/completion",
            "params": {
                "textDocument": {"uri": uri},
                "position": lsp_position(source, offset),
            },
        }
    )
    result = session.receive_until(lambda message: message.get("id") == request_id)[
        "result"
    ]
    return {item["label"] for item in result["items"]}


def test_path_dependency_tooling(executable, root):
    app = root / "app"
    dependency = root / "math"
    app_path = app / "src/main.gti"
    dependency_path = dependency / "lib/counter.gti"

    app_source = (
        "import math.counter;\n"
        "int main() {\n"
        "  math::Counter counter = math::Counter();\n"
        "  return counter.value();\n"
        "}\n"
    )
    dependency_source = (
        (
            'export module counter;\n'
            '#if defined(PROJECT_FEATURE)\n'
            'namespace math {\n'
            'export class Counter {\n'
            'public: Counter() = default;\n'
            '  int value() { return 7; }\n'
            '  int doubled() { return 14; }\n'
            '};\n'
            '}\n'
            '#endif\n'
        )
    )
    write(app_path, app_source)
    write(dependency_path, dependency_source)
    write(
        app / "gti.toml",
        "manifest-version = 1\n\n"
        "[package]\n"
        'name = "app"\n'
        'version = "0.1.0"\n\n'
        "[dependencies]\n"
        'math = { path = "../math" }\n\n'
        "[targets.app]\n"
        'kind = "executable"\n'
        'root = "src/main.gti"\n',
    )
    write(
        dependency / "gti.toml",
        (
            'manifest-version = 1\n'
            '\n'
            '[package]\n'
            'name = "math"\n'
            'version = "1.0.0"\n'
            'source-root = "lib"\n'
            '\n'
            '[build]\n'
            'defines = ["PROJECT_FEATURE"]\n'
            '\n'
            '[modules]\n'
            'counter = "lib/counter.gti"\n'
        ),
    )

    session = LspSession(executable)
    try:
        initialized = initialize(session, watched_files=True)
        legend = initialized["result"]["capabilities"]["semanticTokensProvider"][
            "legend"
        ]
        app_uri = open_document(session, app_path, app_source)
        initial_diagnostics = diagnostics_for(session, app_uri, version=1)
        assert (initial_diagnostics == []), initial_diagnostics

        labels = completion_labels(session, 2, app_uri, app_source)
        assert {"value", "doubled"}.issubset(labels), labels

        value_use = app_source.index("value")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 3,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": app_uri},
                    "position": lsp_position(app_source, value_use + 1),
                },
            }
        )
        definition = session.receive_until(lambda message: message.get("id") == 3)[
            "result"
        ]
        assert definition["uri"] == dependency_path.resolve().as_uri(), definition

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "textDocument/hover",
                "params": {
                    "textDocument": {"uri": app_uri},
                    "position": lsp_position(app_source, value_use + 1),
                },
            }
        )
        hover = session.receive_until(lambda message: message.get("id") == 4)[
            "result"
        ]
        assert hover and "value" in json.dumps(hover), hover

        session.send(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/semanticTokens/full",
                "params": {"textDocument": {"uri": app_uri}},
            }
        )
        token_data = session.receive_until(lambda message: message.get("id") == 5)[
            "result"
        ]["data"]
        tokens = semantic_tokens_by_position(token_data)
        counter_position = lsp_position(app_source, app_source.index("Counter"))
        counter_token = tokens[
            (counter_position["line"], counter_position["character"])
        ]
        assert counter_token["type"] == legend["tokenTypes"].index("class"), (
            counter_token,
            legend,
        )

        dependency_uri = open_document(
            session, dependency_path, dependency_source, version=1
        )
        dependency_diagnostics = diagnostics_for(session, dependency_uri, version=1)
        assert all(
            item.get("code") == "GTI-S2075" for item in dependency_diagnostics
        ), dependency_diagnostics

        dirty_dependency = dependency_source.replace(
            "int value() { return 7; }", "int answer() { return 9; }"
        )
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": dependency_uri, "version": 2},
                    "contentChanges": [{"text": dirty_dependency}],
                },
            }
        )
        broken = diagnostics_for(
            session,
            app_uri,
            version=1,
            predicate=lambda items: any(
                item.get("code") == "GTI-S2000" or item.get("code") == "GTI-S2001"
                for item in items
            ),
        )
        assert any("value" in item["message"] for item in broken), broken

        updated_app = app_source.replace("counter.value()", "counter.answer()")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": app_uri, "version": 2},
                    "contentChanges": [{"text": updated_app}],
                },
            }
        )
        updated_diagnostics = diagnostics_for(session, app_uri, version=2)
        assert (updated_diagnostics == []), updated_diagnostics
        labels = completion_labels(session, 6, app_uri, updated_app)
        assert "answer" in labels and "value" not in labels, labels

        answer_use = updated_app.index("answer")
        session.send(
            {
                "jsonrpc": "2.0",
                "id": 7,
                "method": "textDocument/definition",
                "params": {
                    "textDocument": {"uri": app_uri},
                    "position": lsp_position(updated_app, answer_use + 1),
                },
            }
        )
        dirty_definition = session.receive_until(
            lambda message: message.get("id") == 7
        )["result"]
        assert dirty_definition["uri"] == dependency_uri, dirty_definition
    finally:
        session.close()


def test_dependency_warning_policy(executable, root):
    app = root / "warning-app"
    dependency = root / "warning-library"
    app_path = app / "src/main.gti"
    dependency_path = dependency / "src/value.gti"
    app_source = (
        "import library.value;\n"
        "int main() { mut int own = 0; return library::value() + own; }\n")
    dependency_source = (
        (
            'export module value;\n'
            'namespace library { export int value() { mut int value = 0; return value; } }\n'
        ))
    write(app_path, app_source)
    write(dependency_path, dependency_source)
    manifest_path = app / "gti.toml"
    base_manifest = (
        'manifest-version = 1\n[package]\nname = "warning_app"\n'
        'version = "1.0.0"\n[dependencies]\nlibrary = { path = "../warning-library" }\n'
        '[targets.app]\nkind = "executable"\nroot = "src/main.gti"\n')
    write(manifest_path, base_manifest)
    write(dependency / "gti.toml",
          (
              'manifest-version = 1\n'
              '[package]\n'
              'name = "warning_library"\n'
              'version = "1.0.0"\n'
              '[profiles.dev]\n'
              'dependency-warnings = false\n'
              '\n'
              '[modules]\n'
              'value = "src/value.gti"\n'
          ))

    session = LspSession(executable)
    try:
        initialize(session, watched_files=True)
        app_uri = open_document(session, app_path, app_source)
        dependency_uri = dependency_path.resolve().as_uri()

        def publications_for_both():
            publications = {}

            def received(message):
                if message.get("method") == "textDocument/publishDiagnostics":
                    params = message["params"]
                    if params.get("uri") in (app_uri, dependency_uri):
                        publications[params["uri"]] = params["diagnostics"]
                return (len(publications) == 2 and any(
                    item.get("code") == "GTI-S2096"
                    for item in publications.get(app_uri, [])))

            session.receive_until(received)
            return publications

        initial = publications_for_both()
        assert [item.get("code") for item in initial[app_uri]] == ["GTI-S2096"], initial
        assert [item.get("code") for item in initial[dependency_uri]] == ["GTI-S2096"], initial

        quiet_profile = "\n[profiles.dev]\ndependency-warnings = false\n"

        def changed_manifest(text):
            write(manifest_path, text)
            session.send({"jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
                          "params": {"changes": [
                              {"uri": manifest_path.resolve().as_uri(), "type": 2}]}})

        changed_manifest(base_manifest + quiet_profile)
        suppressed = publications_for_both()
        assert [item.get("code") for item in suppressed[app_uri]] == ["GTI-S2096"], suppressed
        assert suppressed[dependency_uri] == [], suppressed
        session.send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover",
                      "params": {"textDocument": {"uri": app_uri},
                                 "position": lsp_position(app_source, app_source.index("value()") + 1)}})
        hover = session.receive_until(lambda message: message.get("id") == 2)["result"]
        assert hover and "value" in json.dumps(hover), hover

        changed_manifest(base_manifest + quiet_profile + 'disabled-warnings = ["unused-mut"]\n')
        grouped = diagnostics_for(session, app_uri, version=1,
                                  predicate=lambda items: not items)
        assert (grouped == []), grouped
        changed_manifest(base_manifest + quiet_profile)
        retained = diagnostics_for(session, app_uri, version=1,
                                   predicate=lambda items: any(
                                       item.get("code") == "GTI-S2096" for item in items))
        assert [d["code"] for d in retained] == ["GTI-S2096"], retained

        write(dependency_path,
              (
                  'export module value;\n'
                  'namespace library { export int value() { return missing; } }\n'
              ))
        session.send({"jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
                      "params": {"changes": [{"uri": dependency_uri, "type": 2}]}})
        error = diagnostics_for(session, dependency_uri,
                                predicate=lambda items: any(
                                    item.get("severity") == 1 for item in items))
        assert any(item.get("code") == "GTI-S2001" for item in error), error
        write(dependency_path, dependency_source)
        session.send({"jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
                      "params": {"changes": [{"uri": dependency_uri, "type": 2}]}})
        recovered = publications_for_both()
        assert recovered[dependency_uri] == [], recovered
        assert [item.get("code") for item in recovered[app_uri]] == ["GTI-S2096"], recovered

        # A dependency opened as its own project is now the selected package;
        # its own warnings must remain visible even though the app suppressed it.
        open_document(session, dependency_path, dependency_source)
        selected = diagnostics_for(session, dependency_uri, version=1,
                                   predicate=lambda items: any(
                                       item.get("code") == "GTI-S2096" for item in items))
        assert [item.get("code") for item in selected] == ["GTI-S2096"], selected
        assert not (app / "build").exists(), "warning policy should not build state"
    finally:
        session.close()


def test_read_only_git_failure(executable, root):
    project = root / "locked-app"
    source_path = project / "src/main.gti"
    source = "import missing.unit;\nint main() { return 0; }\n"
    write(source_path, source)
    manifest_path = project / "gti.toml"
    write(
        manifest_path,
        "manifest-version = 1\n\n"
        "[package]\n"
        'name = "locked_app"\n'
        'version = "0.1.0"\n\n'
        "[dependencies]\n"
        'missing = { git = "https://example.invalid/missing.git", '
        'rev = "0000000000000000000000000000000000000000" }\n\n'
        "[targets.locked_app]\n"
        'kind = "executable"\n'
        'root = "src/main.gti"\n',
    )

    session = LspSession(executable)
    try:
        initialize(session)
        open_document(session, source_path, source)
        manifest_diagnostics = diagnostics_for(
            session,
            manifest_path.resolve().as_uri(),
            predicate=lambda items: any(
                item.get("code") == "GTI-B1701" for item in items
            ),
        )
        assert any(item.get("code") == "GTI-B1701" for item in manifest_diagnostics)
        assert not (project / "build").exists(), "LSP project resolution built state"
        assert not (project / "gti.lock").exists(), "LSP project resolution fetched"

        lock_path = project / "gti.lock"
        write(lock_path, "not valid toml [\n")
        session.send(
            {
                "jsonrpc": "2.0",
                "method": "workspace/didChangeWatchedFiles",
                "params": {
                    "changes": [
                        {"uri": lock_path.resolve().as_uri(), "type": 2}
                    ]
                },
            }
        )
        lock_diagnostics = diagnostics_for(
            session,
            lock_path.resolve().as_uri(),
            predicate=lambda items: any(
                item.get("code") == "GTI-B1702" for item in items
            ),
        )
        assert any(item.get("code") == "GTI-B1702" for item in lock_diagnostics)
        assert not (project / "build").exists(), "lock refresh built project state"
    finally:
        session.close()


def test_scoped_configuration_flags(executable, root):
    project = root / "scoped-flags"
    manifest_path = project / "gti.toml"
    manifest = (
        'manifest-version = 1\n[package]\nname = "flags"\nversion = "0.1.0"\n'
        '[build]\ndefines = ["PACKAGE_FLAG"]\n'
        '[profiles.dev]\ndefines = ["DEBUG"]\n'
        '[profiles.release]\ndefines = ["RELEASE_ONLY"]\n'
        '[targets.game]\nkind = "executable"\nroot = "src/game.gti"\n'
        'defines = ["GAME"]\n'
        '[targets.tool]\nkind = "executable"\nroot = "src/tool.gti"\n'
        'defines = ["TOOL"]\n'
    )
    write(manifest_path, manifest)
    game = (
        '#if defined(PACKAGE_FLAG) && defined(DEBUG) && defined(GAME)\n'
        'class Counter { public: Counter() = default; int value() { return 0; } };\n'
        '#else\n#error "game configuration missing"\n#endif\n'
        'int main() { Counter counter{}; return counter.value(); }\n'
    )
    tool = (
        '#if defined(PACKAGE_FLAG) && defined(DEBUG) && defined(TOOL)\n'
        'int main() { return 0; }\n'
        '#else\n#error "tool configuration missing"\n#endif\n'
    )
    shared = (
        '#if defined(PACKAGE_FLAG) && defined(DEBUG)\n'
        'int shared() { return 0; }\n'
        '#else\n#error "shared profile configuration missing"\n#endif\n'
        '#if defined(GAME) || defined(TOOL) || defined(RELEASE_ONLY)\n'
        '#error "unselected configuration leaked"\n#endif\n'
    )
    for name, text in (("game", game), ("tool", tool), ("shared", shared)):
        write(project / f"src/{name}.gti", text)
    session = LspSession(executable)
    try:
        initialize(session, watched_files=True)
        game_uri = open_document(session, project / "src/game.gti", game)
        initial = diagnostics_for(session, game_uri, version=1)
        assert initial == [], initial
        assert "value" in completion_labels(session, 2, game_uri, game)
        tool_uri = open_document(session, project / "src/tool.gti", tool)
        assert diagnostics_for(session, tool_uri, version=1) == []
        shared_uri = open_document(session, project / "src/shared.gti", shared)
        shared_diagnostics = diagnostics_for(session, shared_uri, version=1)
        assert shared_diagnostics == [], shared_diagnostics

        # Profile changes must invalidate diagnostics and completion snapshots.
        write(manifest_path, manifest.replace('defines = ["DEBUG"]', 'defines = []'))
        session.send({
            "jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
            "params": {"changes": [{"uri": manifest_path.resolve().as_uri(), "type": 2}]},
        })
        errors = diagnostics_for(session, game_uri,
            predicate=lambda items: any("game configuration missing" in item["message"] for item in items))
        assert any("game configuration missing" in item["message"] for item in errors)
        assert "value" not in completion_labels(session, 3, game_uri, game)

        write(manifest_path, manifest)
        session.send({
            "jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
            "params": {"changes": [{"uri": manifest_path.resolve().as_uri(), "type": 2}]},
        })
        assert diagnostics_for(session, game_uri, predicate=lambda items: not items) == []
        assert "value" in completion_labels(session, 4, game_uri, game)

        # The same invalidation path also responds to target-only changes.
        write(manifest_path, manifest.replace('defines = ["GAME"]', 'defines = []'))
        session.send({
            "jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
            "params": {"changes": [{"uri": manifest_path.resolve().as_uri(), "type": 2}]},
        })
        errors = diagnostics_for(session, game_uri,
            predicate=lambda items: any("game configuration missing" in item["message"] for item in items))
        assert any("game configuration missing" in item["message"] for item in errors)
        # Unchanged tool diagnostics may be deduplicated, or consumed while
        # awaiting the game publication. Request a fresh document generation.
        session.send({
            "jsonrpc": "2.0", "method": "textDocument/didChange",
            "params": {"textDocument": {"uri": tool_uri, "version": 2},
                       "contentChanges": [{"text": tool}]},
        })
        assert diagnostics_for(session, tool_uri, version=2) == []
    finally:
        session.close()


def test_contract_edits(executable, root):
    path = root / "function-contracts/main.gti"
    source = (
        'namespace device {\n'
        '[[attribute]] struct channel { uint64_t id = 0; public: channel() = default; };\n'
        '}\n'
        '[[device::channel(7)]] int sample() { return 7; }\n'
        'int main() { return sample(); }\n'
    )
    write(path, source)
    session = LspSession(executable)
    try:
        initialize(session)
        uri = open_document(session, path, source)

        def change(text, version):
            session.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                          "params": {"textDocument": {"uri": uri, "version": version},
                                     "contentChanges": [{"text": text}]}})

        def query(request, method, text, at):
            session.send({"jsonrpc": "2.0", "id": request, "method": "textDocument/" + method,
                          "params": {"textDocument": {"uri": uri},
                                     "position": lsp_position(text, at)}})
            return session.receive_until(lambda msg: msg.get("id") == request)["result"]

        assert not diagnostics_for(session, uri, 1)
        marker = query(2, "definition", source, source.index("channel(7)") + 1)
        assert marker and marker["range"]["start"]["line"] == 1, marker
        shifted = "// updated 📡\n" + source
        for version, text in [(1, source), (2, shifted), (4, source)]:
            if version != 1:
                change(text, version)
                assert not diagnostics_for(session, uri, version)
            at = text.rindex("sample") + 1
            hover = query(version * 10, "hover", text, at)["contents"]["value"]
            line = text[:text.index("[[device")].count("\n")
            assert "sample" in hover and "channel" in hover and f"main.gti:{line+1}" in hover, hover
            target = query(version * 10 + 1, "definition", text, at)
            assert target["range"]["start"]["line"] == line, target
            if version == 2:
                change(text.replace("channel(7)", 'channel("bad")'), 3)
                assert diagnostics_for(session, uri, 3)
        plain = source.replace("[[device::channel(7)]] ", "")
        change(plain, 5)
        assert not diagnostics_for(session, uri, 5)
        hover = query(50, "hover", plain, plain.rindex("sample") + 1)
        assert "channel" not in hover["contents"]["value"], hover
    finally:
        session.close()


def test_environment_switch(executable, root):
    project = root / "environment-selection"
    manifest = 'manifest-version = 1\n[package]\nname = "switcher"\nversion = "0.1.0"\n'
    for name, role in (("app", "desktop"), ("api", "server")):
        manifest += (
            f'[targets.{name}]\nkind = "executable"\nroot = "src/main.gti"\n'
            f'environment = "{role}"\n[environments.{name}]\ntarget = "{name}"\n'
        )
    write(project / "gti.toml", manifest)
    source = (
        '[[environment("desktop")]]\nint select_local() { return 0; }\n'
        '[[environment("server")]]\nint select_other() { return 1; }\n'
        'int main() { return select_local(); }\n'
    )
    write(project / "src/main.gti", source)
    session = LspSession(executable)
    try:
        initialize(session, initialization_options={"environment": "app"})
        uri = open_document(session, project / "src/main.gti", source)
        initial = diagnostics_for(session, uri, version=1)
        assert initial == [], initial

        def query(request_id, method, offset):
            session.send({
                "jsonrpc": "2.0", "id": request_id, "method": "textDocument/" + method,
                "params": {"textDocument": {"uri": uri}, "position": lsp_position(source, offset)}
            })
            message = session.receive_until(lambda msg: msg.get("id") == request_id)
            return message["result"]

        use = source.rindex("select_local")
        hover = query(2, "hover", use + 2)
        assert "desktop" in hover["contents"]["value"], hover
        definition = query(3, "definition", use + 2)
        assert definition["range"]["start"]["line"] == 1, definition
        annotation = query(4, "definition", source.index("select_local") + 2)
        assert annotation["range"]["start"]["line"] == 0, annotation

        def candidates(request_id):
            result = query(request_id, "completion", use + len("select_"))
            return {item["label"] for item in result["items"]}

        assert "select_local" in candidates(5) and "select_other" not in candidates(6)
        for name, active in (("api", "select_other"), ("app", "select_local")):
            session.send({"jsonrpc": "2.0", "method": "workspace/didChangeConfiguration",
                          "params": {"settings": {"gti": {"environment": name}}}})
            items = diagnostics_for(session, uri, predicate=lambda ds: bool(ds) == (name == "api"))
            if items:
                assert "server" in json.dumps(items) and "select_local" in json.dumps(items), items
            assert candidates(7 if name == "api" else 8) & {"select_local", "select_other"} == {active}
    finally:
        session.close()


def test_standalone_compatibility(executable, root):
    source_path = root / "standalone.gti"
    source = "int standalone_value() { return 1; }\n"
    write(source_path, source)
    session = LspSession(executable)
    try:
        initialize(session)
        uri = open_document(session, source_path, source)
        standalone_diagnostics = diagnostics_for(session, uri, version=1)
        assert standalone_diagnostics == [], standalone_diagnostics
    finally:
        session.close()


def test_generated_declarations(executable, root):
    import shutil
    fixture = pathlib.Path(__file__).parent / "project/declaration_pairs/device"
    project = root / "generation"
    shutil.copytree(fixture, project)
    path = project / "app/src/simulator.gti"
    source = path.read_text().replace("sample()", "read_temperature()")
    write(path, source)
    session = LspSession(executable)
    try:
        initialize(session, initialization_options={"environment": "simulator"})
        uri = open_document(session, path, source)

        def query(request_id, method):
            session.send({
                "jsonrpc": "2.0", "id": request_id, "method": method,
                "params": {"textDocument": {"uri": uri, "version": 1},
                           "position": lsp_position(source, source.index("read_temperature") + 4)}
            })
            return session.receive_until(lambda msg: msg.get("id") == request_id)["result"]

        diagnostics = diagnostics_for(session, uri, 1)
        assert not diagnostics, diagnostics
        hover = query(2, "textDocument/hover")["contents"]["value"]
        assert "Generated by" in hover and "simulator" in hover, hover
        assert "(inactive)" not in hover, hover
        definition = query(3, "textDocument/definition")
        assert definition["uri"].endswith("/sensors.gti"), definition
        original = (path.parent / "sensors.gti").read_text()
        line = original[:original.index("read_temperature")].count("\n")
        assert definition["range"]["start"]["line"] == line, definition
        preview = query(4, "gti/inspectMacroExpansion")
        assert preview["readOnly"] and "return 19" in preview["text"], preview
        assert preview["declaration"]["uri"].endswith("/generator.gti"), preview
        assert "read_temperature" in json.dumps(query(5, "textDocument/completion"))
        # The fixture is a tracked macro input, outside the runtime source graph.
        data = project / "codegen/temperature.txt"
        write(data, "28")
        session.send({"jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
                      "params": {"changes": [{"uri": data.resolve().as_uri(), "type": 2}]}})
        assert not diagnostics_for(session, uri, 1)
        preview = query(6, "gti/inspectMacroExpansion")
        assert "return 28" in preview["text"], preview
        session.send({"jsonrpc": "2.0", "method": "workspace/didChangeConfiguration",
                      "params": {"settings": {"gti": {"environment": "hardware"}}}})
        assert not diagnostics_for(session, uri, 1)
        assert query(7, "gti/inspectMacroExpansion") is None
        assert "Generated by" not in query(8, "textDocument/hover")["contents"]["value"]
    finally:
        session.close()


def test_tracked_output_diagnostics(executable, root):
    project = root / "tracked-outputs"
    app = project / "app"
    manifest = app / "gti.toml"
    target = app / "src/main.gti"
    producer = project / "gen/src/inventory.gti"
    input_file = project / "gen/name.txt"
    source = "int main() { return 0; }\n"
    write(target, source)
    write(
        manifest,
        """manifest-version = 1
[package]
name = "app"
version = "0.1.0"
[targets.app]
kind = "executable"
root = "src/main.gti"
[build-dependencies]
gen = { path = "../gen" }
[outputs.inventory]
producer = "gen.inventory.emit"
targets = ["app"]
files = ["inventory.json"]
""",
    )
    write(
        project / "gen/gti.toml",
        """manifest-version = 1
[package]
name = "gen"
version = "0.1.0"
[modules]
inventory = "src/inventory.gti"
""",
    )
    write(
        producer,
        """export module inventory;
import std.macro;
import std.syntax;
import std.string_view;

export #macro(proc) std::syntax::expr emit(std::syntax::tokens input) {
  auto at = std::syntax::location(input, 0u64, 1u64);
  auto observed = std::macro::definition().read("name.txt");
  if (!observed) return std::syntax::fail(at, "missing output name");
  mut auto result = std::syntax::identifier("file", at);
  result = std::syntax::join(result, std::syntax::punctuation("(", at));
  result = std::syntax::join(result, std::syntax::string_literal(observed->contents(), at));
  result = std::syntax::join(result, std::syntax::punctuation(",", at));
  result = std::syntax::join(result, std::syntax::string_literal("{}", at));
  return std::syntax::parse(std::syntax::join(result, std::syntax::punctuation(")", at)));
}
""",
    )
    write(input_file, "wrong.json")
    session = LspSession(executable)
    try:
        initialize(session, watched_files=True, related_information=True)
        open_document(session, target, source)
        manifest_uri = manifest.resolve().as_uri()
        producer_uri = producer.resolve().as_uri()
        received = diagnostics_for(
            session, manifest_uri,
            predicate=lambda rows: any("undeclared output" in row["message"] for row in rows),
        )
        problem = next(row for row in received if "undeclared output" in row["message"])
        assert problem["source"] == "gti", problem
        assert any(
            info["location"]["uri"] == producer_uri
            for info in problem["relatedInformation"]
        ), problem
        assert not (app / "build").exists()
        write(input_file, "inventory.json")
        session.send({
            "jsonrpc": "2.0", "method": "workspace/didChangeWatchedFiles",
            "params": {"changes": [{"uri": input_file.resolve().as_uri(), "type": 2}]},
        })
        assert diagnostics_for(session, manifest_uri, predicate=lambda rows: not rows) == []
        assert not (app / "build").exists()
    finally:
        session.close()


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: lsp_project_facts_test.py /path/to/gti_lsp")
    with tempfile.TemporaryDirectory(prefix="gti-lsp-project-facts-") as temp:
        root = pathlib.Path(temp)
        test_path_dependency_tooling(sys.argv[1], root)
        test_dependency_warning_policy(sys.argv[1], root)
        test_read_only_git_failure(sys.argv[1], root)
        test_scoped_configuration_flags(sys.argv[1], root)
        test_contract_edits(sys.argv[1], root)
        test_environment_switch(sys.argv[1], root)
        test_generated_declarations(sys.argv[1], root)
        test_tracked_output_diagnostics(sys.argv[1], root)
        test_standalone_compatibility(sys.argv[1], root)


if __name__ == "__main__":
    main()
