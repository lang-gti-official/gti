"""End-to-end exercise of declared roles, optional adapters and artifacts."""
import json
import pathlib
import subprocess
import sys


def package(name):
    return f'manifest-version = 1\n[package]\nname = "{name}"\nversion = "0.1.0"\n'


def exercise(roles):
    root = pathlib.Path(roles[0])
    app = root / "app"
    (app / "src").mkdir(parents=True)

    def invoke(*args, success=True):
        result = subprocess.run([sys.argv[1], *args], cwd=app, capture_output=True, text=True)
        if result.returncode != (0 if success else 65):
            raise AssertionError((args, result.returncode, result.stdout, result.stderr))
        if not success:
            return result.stderr
        return result.stdout + result.stderr if "--verbose" in args else result.stdout

    # Documentation of an executable must analyze it under its own role.
    docs = package("consumer")
    for role in roles:
        docs += (f'[targets.run_{role}]\nkind = "executable"\n'
                 f'root = "src/{role}.gti"\nenvironment = "{role}"\n')
        (app / f"src/{role}.gti").write_text(
            f'[[environment("{role}")]]\nint main() {{ return 0; }}\n')
    (app / "gti.toml").write_text(docs)
    assert json.loads(invoke("doc", "--format", "json", "--output", "-"))

    approved = [f"{name}@0.1.0" for name in roles]
    manifest = (package("consumer") + "[build]\nallow-build-scripts = "
                + json.dumps(approved) + "\n[dependencies]\n")
    for role in roles:
        manifest += f'{role} = {{ path = "../{role}", optional = true }}\n'
    manifest += '[modules]\nactions = "src/actions.gti"\n'
    shared = "export module actions;\n"
    for role in roles:
        adapter = root / role
        (adapter / "src").mkdir(parents=True)
        (adapter / "gti.toml").write_text(
            package(role) + f'requires-capabilities = ["{role}"]\n'
            '[modules]\nimpl = "src/impl.gti"\n'
            '[package.build-script]\ncommand = ["python3", "record.py"]\ninputs = ["record.py"]\n')
        (adapter / "record.py").write_text(
            'from pathlib import Path\nPath("was-built").touch()\n')
        (adapter / "src/impl.gti").write_text(
            f'export module impl;\nexport int adapter_{role}() {{ return 0; }}\n')
        manifest += f'''[features.{role}]
dependencies = ["{role}"]
[policies.{role}]
allow = ["{role}"]
[targets.run_{role}]
kind = "executable"
root = "src/{role}.gti"
environment = "{role}"
policy = "{role}"
[environments.pick_{role}]
target = "run_{role}"
features = ["{role}"]
'''
        shared += (f'[[environment("{role}")]]\n'
                   f'export void show_{role}() {{ std::println("only_{role}"); }}\n')
        (app / f"src/{role}.gti").write_text(
            f'import actions;\nimport {role}.impl;\n'
            f'int main() {{ show_{role}(); return adapter_{role}(); }}\n')
    (app / "gti.toml").write_text(manifest)
    (app / "src/actions.gti").write_text(shared)
    for role in roles:
        high = json.loads(invoke("build", "--environment", "pick_" + role, "--plan-json"))
        low = json.loads(invoke("build", "run_" + role, "--feature", role, "--plan-json"))
        assert high.pop("preset") == "pick_" + role
        assert low.pop("preset") is None and high == low, (high, low)
        assert high["environment"] == role and high["features"] == [role]
        assert len(high["packages"]) == 2
    # Planning and rejected builds must never run even an approved adapter.
    first, second = roles
    assert second in invoke("build", "run_" + first, "--feature", first,
                            "--feature", second, success=False)
    assert not any((root / name / "was-built").exists() for name in roles)
    invoke("build", "--environment", "pick_" + first)
    assert (root / first / "was-built").exists()
    assert not (root / second / "was-built").exists()
    invoke("build", "--all-environments", "--jobs", "2")
    assert (root / second / "was-built").exists()
    for role, other in (roles, roles[::-1]):
        binary, = (app / "build/gti/dev").rglob("run_" + role)
        assert subprocess.check_output([binary], text=True).strip() == "only_" + role
        assert ("only_" + other).encode() not in binary.read_bytes()
        assert "cache hit" in invoke("build", "run_" + role, "--feature", role,
                                    "--verbose")
        invoke("build", "--environment", "pick_" + role, "--build-report", "report.json")
        invoke("verify", "--build-report", "report.json")
        path = app / f"src/{role}.gti"
        original = path.read_text()
        path.write_text(original.replace("show_" + role, "show_" + other))
        assert other in invoke("check", "--environment", "pick_" + role, success=False)
        path.write_text(original.replace("return adapter_", 'std::println("edited"); return adapter_'))
        invoke("build", "--environment", "pick_" + role)
        assert subprocess.check_output([binary], text=True).splitlines() == ["only_" + role, "edited"]
        path.write_text(original)
        assert other in invoke("build", "run_" + role, "--feature", role,
                               "--feature", other, success=False)
        invoke("build", "--environment", "pick_" + role)
        assert subprocess.check_output([binary], text=True).strip() == "only_" + role
    print(*roles, sep=" and ", end=" passed\n")


exercise(("desktop", "server"))
exercise(("hardware", "simulator"))
