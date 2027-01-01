"""Run in the transcript's disposable workspace. The GTI compiler stays external."""
import json
from pathlib import Path
import subprocess
import sys


def check_pair(producer, consumer, marker, action, argument, result, body):
    root = Path(producer)
    src = root / "src"
    src.mkdir(parents=True)
    manifest = ('manifest-version = 1\n[package]\nname = "publisher"\nversion = "0.1.0"\n'
                '[modules]\nmarkers = "src/markers.gti"\napi = "src/api.gti"\n'
                'other = "src/other.gti"\n')
    for role in (producer, consumer):
        manifest += (f'[targets.{role}]\nkind = "executable"\nroot = "src/{role}.gti"\n'
                     f'environment = "{role}"\n[environments.{role}]\ntarget = "{role}"\n')
        (src / f"{role}.gti").write_text(
            'import markers;\nimport api;\nimport other;\nint main() { return 0; }\n')
    (root / "gti.toml").write_text(manifest)
    namespace, name = marker.split("::")
    local_name = "client_component" if consumer == "desktop" else "fixture"
    local_marker = namespace + "::" + local_name
    (src / "markers.gti").write_text(f'''export module markers;
export namespace {namespace} {{
  [[attribute]] struct {local_name} {{ public: {local_name}() = default; }};
  [[attribute]] struct {name} {{
    uint64_t number = 3;
    public: {name}() = default;
  }};
}}
''')
    api = src / "api.gti"
    original = f'''export module api;
import markers;
[[environment("{producer}")]]
[[{marker}(7)]]
export {result} {action}({argument}) {{ {body} }}
export int helper() {{ return 1; }}
[[environment("{consumer}")]]
export [[{local_marker}]] int local_entry() {{ return 0; }}
'''
    api.write_text(original)
    other = src / "other.gti"
    other.write_text(f'export module other;\nimport markers;\n'
                     f'export [[{marker}(9)]] int unrelated() {{ return 2; }}\n')

    def run(*args, ok=True):
        p = subprocess.run([sys.argv[1], *args], cwd=root, capture_output=True, text=True)
        assert p.returncode == (0 if ok else 65), (args, p.returncode, p.stdout, p.stderr)
        if not ok:
            if args[0] == "contracts":
                assert not p.stdout, p.stdout
            return p.stderr
        return p.stdout

    def query(*selection, modules=("api",), attribute=marker, ok=True):
        text = run("contracts", *selection, "--attribute", "markers:" + attribute,
                   *(a for m in modules for a in ("--module", m)), ok=ok)
        return json.loads(text) if ok else text

    paired = ("--environment", producer, "--consumer-environment", consumer)
    snapshot = query(*paired)
    assert snapshot == query(producer)
    assert snapshot["version"] == 1
    published, = snapshot["functions"]
    assert published["name"] == action and published["async"] == result.startswith("async ")
    assert published["availability"] == [producer]
    attr, = published["attributes"]
    field, = attr["value"]["fields"]
    assert field["name"] == "number" and field["magnitude"] == 7
    assert "helper" not in json.dumps(snapshot)
    assert not query(consumer)["functions"]
    local = query(consumer, attribute=local_marker)
    assert [f["name"] for f in local["functions"]] == ["local_entry"]
    assert local["key"] != snapshot["key"]
    assert query(producer, modules=("other", "api")) == query(
        producer, modules=("api", "other", "api"))
    assert len(query(producer, modules=("api", "other"))["functions"]) == 2
    assert not (root / "build").exists()
    key = snapshot["key"]
    other.write_text(other.read_text().replace("(9)", "(10)"))
    assert query(*paired)["key"] == key
    api.write_text("// relocated\n" + original.replace(body, "return 1;"))
    moved = query(*paired)
    assert moved["key"] == key and moved["functions"][0]["source"] != published["source"]
    for edit in (original.replace("(7)", "(8)"), original.replace(action, action + "_new")):
        api.write_text(edit)
        assert query(*paired)["key"] != key
    api.write_text(original.replace("(7)", '("wrong")'))
    query(*paired, ok=False)
    api.write_text(original)
    assert query(*paired) == snapshot
    # The same public name is insufficient if its representation differs.
    changed = manifest.replace(f'environment = "{consumer}"',
                               f'environment = "{consumer}"\ndefines = ["LOCAL"]')
    (root / "gti.toml").write_text(changed)
    dto = """#if defined(LOCAL)
export struct Payload { int id = 0; public: Payload() = default; };
#else
export struct Payload { uint64_t id = 0; public: Payload() = default; };
#endif
"""
    api.write_text(original.replace("import markers;\n", "import markers;\n" + dto)
                   .replace(f"{action}({argument})", f"{action}(Payload data)"))
    assert query(producer)["functions"]
    assert "GTI-S2155" in query(*paired, ok=False)
    (root / "gti.toml").write_text(manifest)
    assert query(*paired)["functions"]
    api.write_text(original)
    run("format", "src/api.gti")
    run("format", "--check", "src/api.gti")
    assert query(*paired)["key"] == key
    for role in (producer, consumer):
        run("run", "--environment", role)
    entry = src / f"{consumer}.gti"
    entry.write_text(entry.read_text().replace("return 0;", action + "(" +
                                              ("1" if argument else "") + "); return 0;"))
    assert "GTI-S2147" in run("check", consumer, ok=False)


check_pair("server", "desktop", "framework::action", "get_user", "uint64_t id",
           "async int", "return 42;")
print("desktop and server passed")
check_pair("hardware", "simulator", "device::channel", "read_temperature", "",
           "float", "return 20.0f32;")
print("hardware and simulator passed")
