"""Check declaration registration and peer isolation in disposable projects."""

import pathlib
import shutil
import tempfile

from exercise import invoke


def replace(path, old, new):
    text = path.read_text()
    assert old in text, (path, old)
    path.write_text(text.replace(old, new, 1))


def copy_project(destination):
    for name in ("app", "codegen"):
        shutil.copytree(name, destination / name, ignore=shutil.ignore_patterns("build", "gti.lock"))
    return destination / "app"


def marker_identity(root):
    app = copy_project(root / "identity")
    shadow = app.parent / "shadow"
    (shadow / "src").mkdir(parents=True)
    (shadow / "gti.toml").write_text('''
manifest-version = 1
[package]
name = "shadow"
version = "0.1.0"
[modules]
markers = "src/markers.gti"
''')
    shutil.copyfile(app / "src/markers.gti", shadow / "src/markers.gti")
    replace(app / "gti.toml", "[build-dependencies]", '''
[dependencies]
shadow = { path = "../shadow" }
[build-dependencies]''')
    replace(app / "src/service.gti", "import markers;", "import shadow.markers;")
    invoke(app, "check", "desktop", error="resolves to a different declaration")


def required_interface(root):
    app = copy_project(root / "visibility")
    replace(app / "src/desktop.gti", "import markers;", "")
    invoke(app, "check", "desktop", error="is not a directly selected interface")


def independent_generator(root):
    app = copy_project(root / "independent_generator")
    dependency = app.parent / "codegen"
    generator = dependency / "src/generator.gti"
    fallback = generator.read_text().replace("export module generator;",
                                             "export module codegen.generator;", 1)
    (app / "src/fallback.gti").write_text(fallback)
    replace(app / "gti.toml", 'markers = "src/markers.gti"',
            'markers = "src/markers.gti"\n"codegen.generator" = "src/fallback.gti"')
    replace(dependency / "gti.toml", 'generator = "src/generator.gti"',
            'backup = "src/generator.gti"')
    replace(generator, "export module generator;", "export module backup;")
    invoke(app, "check", "desktop", error="does not declare public module 'generator'")


def producer_intersection(root):
    app = copy_project(root / "restriction")
    replace(app / "src/actions.gti", "[[framework::server(3)]]", '''
[[environment("desktop")]]
[[framework::server(3)]]''')
    log = invoke(app, "check", "desktop", error="No producer role retains declaration")
    assert "actions.gti:" in log and "Producer roles are selected here" in log, log


def intersecting_registrations(root):
    app = copy_project(root / "intersections")
    markers = app / "src/markers.gti"
    with markers.open("a") as output:
        output.write('''
export namespace framework {
  [[attribute]] struct remote_only {
    uint64_t number = 0;
    public: remote_only() = default;
  };
}
''')
    replace(app / "src/actions.gti", "[[framework::server(3)]]", '''
[[framework::remote_only(4)]]
[[framework::server(3)]]''')
    with (app / "gti.toml").open("a") as output:
        output.write('''
[declaration-generators.opposite]
dependency = "codegen"
module = "codegen.generator"
function = "generate"
source-modules = ["actions"]
[declaration-generators.opposite.roles]
service = "primary"
desktop = "secondary"
[declaration-generators.opposite.markers]
"markers:framework::remote_only" = { producers = ["secondary"] }
''')
    invoke(app, "check", "desktop", error="No producer role satisfies all registered markers")
    manifest = app / "gti.toml"
    replace(manifest, 'desktop = "secondary"',
            'desktop = "observer"\nauxiliary = "secondary"')
    with manifest.open("a") as output:
        output.write('''
[targets.auxiliary]
kind = "executable"
root = "src/service.gti"
environment = "auxiliary"
''')
    invoke(app, "check", "desktop", error="No producer role satisfies all registered markers")


def incompatible_contracts(root):
    original = '''[[framework::server(3)]]
export async Reply get_user(int id) {
  return Reply(0, private_lookup(id));
}'''
    variants = (
        ("async", original.replace("export async", "export")),
        ("result", original.replace("async Reply", "async int")),
        ("marker", original.replace("server(3)", "server(9)")),
    )
    for name, variant in variants:
        app = copy_project(root / name)
        replace(app / "gti.toml", '[targets.desktop]\nkind = "executable"',
                '[targets.desktop]\nkind = "executable"\ndefines = ["LOCAL_CONTRACT"]')
        replace(app / "src/actions.gti", original,
                f"#if defined(LOCAL_CONTRACT)\n{variant}\n#else\n{original}\n#endif")
        log = invoke(app, "check", "desktop", error="changes the checked contract")
        assert "actions.gti:" in log and "Producer role 'service' declares it here" in log, log


def private_peer(root):
    app = copy_project(root / "private_peer")
    database = app.parent / "database"
    (database / "src").mkdir(parents=True)
    (database / "gti.toml").write_text('''
manifest-version = 1
[package]
name = "database"
version = "0.1.0"
requires-capabilities = ["storage"]
[package.build-script]
command = ["python3", "sentinel.py"]
inputs = ["sentinel.py"]
[modules]
read = "src/read.gti"
''')
    (database / "src/read.gti").write_text('''
export module read;
export int service_lookup(int id) { return id + 1; }
''')
    (database / "sentinel.py").write_text('''
from pathlib import Path
Path(__file__).with_name("executed").write_text("peer script was run")
raise SystemExit(13)
''')
    manifest = app / "gti.toml"
    replace(manifest, "[build-dependencies]", '''
[dependencies]
database = { path = "../database", optional = true }
[features.storage]
dependencies = ["database"]
defines = ["SERVICE_STORAGE"]
[policies.desktop]
allow = []
[policies.service]
allow = ["storage"]
[build-dependencies]''')
    replace(manifest, 'service = "service"',
            'service = { role = "service", environment = "service" }')
    replace(manifest, 'environment = "service"\n\n[environments.service]',
            'environment = "worker"\npolicy = "service"\n\n[environments.service]')
    replace(manifest, '[environments.service]\ntarget = "service"',
            '[environments.service]\ntarget = "service"\nfeatures = ["storage"]')
    replace(manifest, 'environment = "desktop"\n\n[environments.desktop]',
            'environment = "desktop"\npolicy = "desktop"\n\n[environments.desktop]')
    actions = app / "src/actions.gti"
    replace(actions, '[[environment("service")]]', '[[environment("worker")]]')
    replace(actions, '[[framework::server(3)]]',
            '[[environment("worker")]]\n[[framework::server(3)]]')
    service = app / "src/service.gti"
    replace(service, "import actions;", "import actions;\nimport database.read;")
    replace(service, "auto version = std::getchar();",
            "if (service_lookup(0) != 1) return 3;\n  auto version = std::getchar();")
    invoke(app, "build", "desktop")
    assert not (database / "executed").exists(), database
    replace(database / "src/read.gti", "return id + 1;", "return id + 2;")
    assert "cache hit" in invoke(app, "build", "desktop", "--verbose")
    replace(app / "src/desktop.gti", "import actions;",
            "import actions;\nimport database.read;")
    invoke(app, "check", "desktop", error="database")
    assert not (database / "executed").exists(), database


with tempfile.TemporaryDirectory(dir=".") as directory:
    root = pathlib.Path(directory)
    marker_identity(root)
    required_interface(root)
    independent_generator(root)
    producer_intersection(root)
    intersecting_registrations(root)
    incompatible_contracts(root)
    private_peer(root)
print("registration and peer isolation passed")
