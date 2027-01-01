#!/usr/bin/env python3
"""Local source archive workflow without registry configuration or access."""
import os
import pathlib
import subprocess
import sys
import tempfile

GTI = pathlib.Path(sys.argv[1]).resolve()


def run(root, env, *args, good=True, contains=""):
    result = subprocess.run([str(GTI), "package", *args], cwd=root, env=env,
                            text=True, capture_output=True, timeout=30)
    output = result.stdout + result.stderr
    assert (result.returncode == 0) == good, (args, result.returncode, output)
    assert contains in output, output
    return output


with tempfile.TemporaryDirectory(prefix="gti-package-cli-") as directory:
    root = pathlib.Path(directory)
    package = root / "fixture"
    package.mkdir()
    (package / "gti.toml").write_text(
        'manifest-version = 1\n[package]\nname = "local-package"\n'
        'version = "1.2.3"\ndescription = "Local archive fixture"\nlicense = "MIT"\n')
    (package / "src").mkdir()
    (package / "src" / "unit.gti").write_text(
        'namespace local_package { int value() { return 4; } }\n')
    (package / "untracked.txt").write_text("excluded\n")
    subprocess.run(["git", "init", "-q", str(package)], check=True)
    subprocess.run(["git", "-C", str(package), "add", "gti.toml", "src"], check=True)
    env = dict(os.environ, GTI_REGISTRY_CONFIG=str(root / "missing-registry.toml"),
               GTI_REGISTRY_TOKEN="unused-secret", NO_COLOR="1")
    # Shelf preview and rejection use the same tracked bytes as publication.
    # No credentials, network or real publisher are required for these cases.
    env.pop("GTI_SHELF_PUBLISHER",None)
    def preview(*args):
        return subprocess.run([str(GTI),"publish",*args],cwd=package,env=env,
                              input="n\n",capture_output=True,text=True,timeout=30)
    for flags,visibility in [([], "public"),(["--private"],"private"),(["--public"],"public")]:
        candidate=preview("--publisher","acme",*flags,"--dry-run")
        assert candidate.returncode==0, candidate.stderr
        assert "acme/local-package@1.2.3 ("+visibility+")" in candidate.stdout
        assert "src/unit.gti" in candidate.stdout and "untracked.txt" not in candidate.stdout
    for flags in [("--private","--public"),("--public","--private")]:
        conflict=preview("--publisher","acme",*flags,"--dry-run")
        assert conflict.returncode and "cannot be combined" in conflict.stderr
    assert preview("--registry","official","--private","--dry-run").returncode
    unit = package / "src" / "unit.gti"
    original = unit.read_text()
    unit.write_text("export module unit;\nexport int broken() { return missing_value; }\n")
    manifest = package / "gti.toml"
    saved = manifest.read_text()
    manifest.write_text(saved + '[modules]\nunit = "src/unit.gti"\n')
    for flags in [("--dry-run",), ("--yes",)]:
        rejected = preview("--publisher", "acme", *flags)
        assert rejected.returncode and "GTI-S2001" in rejected.stderr, rejected.stderr
        assert "src/unit.gti:2:" in rejected.stderr and "publish-check.dir" not in rejected.stderr
    (package / "src" / "local.gti").write_text("export module local;\n")
    unit.write_text('export module unit;\nimport "local.gti";\n')
    missing = preview("--publisher", "acme", "--dry-run")
    assert missing.returncode and "GTI-I0012" in missing.stderr, missing.stderr
    (package / "src" / "local.gti").unlink()
    unit.write_text("export module unit;\nexport int fixed() { return 42; }\n")
    valid = preview("--publisher", "acme", "--dry-run")
    assert valid.returncode == 0, valid.stderr
    unit.write_text(original)
    manifest.write_text(saved)
    cancelled=preview("--publisher","acme")
    assert cancelled.returncode and "Nothing uploaded" in cancelled.stderr
    for args in [("--publisher","../other"),("--name","acme/wrong"),
                 ("--publisher","acme","--registry","official"),("--registry","shelf")]:
        assert preview(*args,"--dry-run").returncode
    output = run(package, env, contains="Packaged local-package@1.2.3")
    archive = package / "build" / "local-package-1.2.3.gtipkg"
    assert archive.is_file() and archive.as_posix() in output
    assert archive.read_bytes().startswith(b"GTIPKG2\n")
    details = run(package, env, "inspect", str(archive), contains="Identity: local-package@1.2.3")
    assert "Format: GTIPKG2" in details and "src/unit.gti" in details
    assert "untracked.txt" not in details
    run(package, env, "verify", str(archive), contains="Verified local-package@1.2.3")
    before = archive.read_bytes()
    run(package, env, good=False, contains="already exists")
    assert archive.read_bytes() == before
    other = root / "other.gtipkg"
    run(package, env, "--output", str(other), contains="Packaged local-package@1.2.3")
    assert other.read_bytes() == before
    broken = root / "broken.gtipkg"
    damaged = bytearray(before)
    damaged[-1] ^= 1
    broken.write_bytes(damaged)
    run(package, env, "verify", str(broken), good=False, contains="GTI-B1718")
    if os.name != "nt":
        archive.unlink()
        (package / "build").rmdir()
        (package / "build").symlink_to(root, target_is_directory=True)
        run(package, env, good=False, contains="build directory")
        assert not (root / archive.name).exists()

print("Local package CLI checks passed.")
