#!/usr/bin/env python3
"""Run a command with a hard time limit (the 45-minute rule): at the limit
the whole process group is stopped and the run ends with exit 124 and a
"CAPPED" line, keeping whatever the command already wrote.

    capped.py MINUTES -- COMMAND [ARGS...]

The limit applies to every long run of the gate (decision.sh parts and the
MacBook runners); a longer limit needs the coordinator's agreement and is
written where it is used."""
import os, signal, subprocess, sys, time


def main() -> int:
    if len(sys.argv) < 4 or sys.argv[2] != "--":
        print(__doc__, file=sys.stderr)
        return 2
    minutes = float(sys.argv[1])
    cmd = sys.argv[3:]
    start = time.time()
    p = subprocess.Popen(cmd, start_new_session=True)
    try:
        return p.wait(timeout=minutes * 60)
    except subprocess.TimeoutExpired:
        for sig in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(p.pid, sig)
            except ProcessLookupError:
                break
            try:
                p.wait(timeout=20)
                break
            except subprocess.TimeoutExpired:
                continue
        print(f"CAPPED: stopped after {(time.time() - start) / 60:.1f} min "
              f"(limit {minutes:g}): {' '.join(cmd)[:200]}", flush=True)
        return 124


if __name__ == "__main__":
    sys.exit(main())
