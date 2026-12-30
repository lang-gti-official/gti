"""One cache folder, one process store, builds with and without the check."""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

namespace = secrets.token_hex(32)
home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
proofs = home / ".gti-macro-producers-v1" / namespace
stores = [proofs] + [home / name / namespace for name in
                     (".gti-macro-libraries-v1", ".gti-macro-expansions-v1")]
assert not any(store.exists() for store in stores)
scale = max(1, float(os.environ.get("GTI_TEST_TIME_SCALE", "1")))
REASON = "Cannot assign to storage while an overlapping borrow"
COMMON = Path("common.txt").read_text()
WRONG = COMMON + Path("wrong.txt").read_text()
RIGHT = COMMON + Path("right.txt").read_text()
MANIFEST = """manifest-version = 1
[package]
name = "stores"
version = "0.1.0"
[targets.app]
kind = "executable"
root = "main.gti"
"""


def write(kind, body):
    if kind == "constant":
        Path("library.gti").write_text("export module library;\n")
        Path("main.gti").write_text(
            "import std.vector;\n" + body +
            "static_assert(probe() == 5);\nint main() { return 7; }\n")
        return
    Path("library.gti").write_text(
        "export module library;\nimport std.syntax;\nimport std.vector;\n" + body +
        """export #macro(proc) std::syntax::expr pick(std::syntax::tokens t) {
    if (probe() != 5) return std::syntax::fail(std::syntax::location(t, 1u64, 2u64), "bad value");
    return std::syntax::parse(std::syntax::slice(t, 1u64, 2u64));
}
""")
    Path("main.gti").write_text('import "library.gti";\nint main() { return pick!({7}); }\n')


def build(native, project, accepted, label):
    # The variables of the caller must not decide which check runs.
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_NATIVE_BORROW")}
    env.update(GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_CACHE_NAMESPACE=namespace)
    env["GTI_NATIVE_BORROW_CHECK"] = "1" if native else "0"
    if project:
        command = [sys.argv[1], "run", "app", "-v", "--offline", "--color=never", "--progress=never"]
    else:
        command = [sys.argv[1], "main.gti", "-o", "result"]
        Path("result").unlink(missing_ok=True)
    result = subprocess.run(command, env=env, text=True, capture_output=True, timeout=120 * scale)
    log = result.stdout + result.stderr
    if accepted:
        code = result.returncode if project else subprocess.run(["./result"], timeout=5).returncode
        assert code == 7, (label, code, log[-3000:])
    else:
        assert result.returncode != 0 and result.returncode != 7 and REASON in log, (label, log[-3000:])
        # Refused before it ran.
        assert "macro-run " not in log and "macro-native " not in log, (label, log[-3000:])
    states = re.findall(r"^macro-proof request=\d+ state=(\w+) ", log, re.M)
    if native:
        assert "hit" not in states and "memory" not in states, (label, states)
        assert "macro-replay" not in log, (label, log[-3000:])
    return states


def saved():
    return sorted(p.name for p in proofs.iterdir()) if proofs.exists() else []


def clear():
    shutil.rmtree(".gti", ignore_errors=True)
    shutil.rmtree("build", ignore_errors=True)
    for store in stores:
        shutil.rmtree(store, ignore_errors=True)


try:
    for project in (False, True):
        manifest = Path("gti.toml")
        manifest.write_text(MANIFEST) if project else manifest.unlink(missing_ok=True)
        for kind in ("macro", "constant"):
            name = f"{'project' if project else 'direct'} {kind}"
            # Without the check first, so that every store is filled.
            clear()
            write(kind, WRONG)
            build(False, project, True, name + ": the earlier check fills")
            filled = saved()
            if kind == "macro":
                assert filled, name + ": no proof was saved, so the test shows nothing"
                if not project:
                    states = build(False, project, True, name + ": the earlier check reads")
                    assert states == ["hit"], (name, states)
            build(True, project, False, name + ": the check reads")
            assert saved() == filled, name + ": the check wrote a proof"
            build(False, project, True, name + ": the earlier check again")

            # With the check first: it leaves nothing to a build without it.
            clear()
            build(True, project, False, name + ": the check comes first")
            assert not saved(), name + ": a refused program was saved"
            build(False, project, True, name + ": a refusal is not reused")
            clear()
            write(kind, RIGHT)
            build(True, project, True, name + ": the check accepts")
            assert not saved(), name + ": the check saved a proof"
            states = build(False, project, True, name + ": the earlier check proves again")
            assert "hit" not in states, (name, states)
finally:
    for store in stores:
        shutil.rmtree(store, ignore_errors=True)
