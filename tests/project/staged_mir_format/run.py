"""Staged MIR format 10 round-trips package constexpr code whose operators take
mutable and consuming receivers. An archive or cache entry carrying an older
format tag (5 to 9) is refused and recomputed with the same answer, never
misread."""
from pathlib import Path
import re
import subprocess
import sys

app = Path("app")
main = app / "src" / "main.gti"
restored = "restored 1 compiled package constexpr programs"


def build(n):
    main.write_text(f"import ui;\nint main() {{ return ui::initial() + ui::run({n}); }}\n")
    run = subprocess.run([sys.argv[1], "run", "--verbose"], cwd=app,
                         capture_output=True, text=True, timeout=300)
    # initial() is run(1) = 38; run(n) = 10 * (n + 2) + 8.
    assert run.returncode == 38 + 10 * (n + 2) + 8, (n, run.returncode, run.stderr)
    return run.stderr


def staged():
    return [p for p in (app / "build").rglob("*")
            if p.suffix in (".gtilib", ".constexpr")]


def tags():
    return {tag for p in staged()
            for tag in re.findall(rb"GTI-STAGED-MIR-\d+\n", p.read_bytes())}


build(2)
assert tags() == {b"GTI-STAGED-MIR-10\n"}, tags()
# An edit to the caller reuses the archived program (the round trip).
assert restored in build(3)
for n, old in enumerate((b"GTI-STAGED-MIR-9", b"GTI-STAGED-MIR-8",
                         b"GTI-STAGED-MIR-7", b"GTI-STAGED-MIR-6",
                         b"GTI-STAGED-MIR-5"), start=4):
    for path in staged():
        path.write_bytes(path.read_bytes().replace(b"GTI-STAGED-MIR-10", old))
    log = build(n)
    assert restored not in log, log
    assert b"GTI-STAGED-MIR-10\n" in tags(), tags()
    # The recomputed program is archived again and reused.
    assert restored in build(n + 10)
