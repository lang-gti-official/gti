#!/usr/bin/env python3
"""Hold the first compiler until both independent source compiles have started."""
import os
from pathlib import Path
import sys
import time

signals = Path(__file__).resolve().parent / "signals"

if sys.argv[1:] == ["prepare"]:
    signals.mkdir(exist_ok=True)
    Path(__file__).chmod(0o755)
    sys.exit(0)

if "-c" in sys.argv or "-E" in sys.argv:
    phase = "compile" if "-c" in sys.argv else "discovery"
    source = next(Path(arg).stem for arg in sys.argv[1:] if arg.endswith(".c"))
    (signals / f"{phase}-{source}.started").touch()
    deadline = time.monotonic() + 8
    while not all((signals / f"{phase}-{name}.started").exists() for name in ("left", "right")):
        if time.monotonic() >= deadline:
            sys.exit(f"another native {phase} did not start")
        time.sleep(0.02)

os.execvp("cc", ["cc", *sys.argv[1:]])
