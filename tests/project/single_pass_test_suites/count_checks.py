"""Count semantic-check entry events, ignoring progress heartbeats and endings."""

import subprocess
import sys

result = subprocess.run(
    [sys.argv[1], "test", "-O0", "--no-cache", "--progress", "plain",
     "--color", "never", "--format", "json"],
    stderr=subprocess.PIPE,
    encoding="utf-8",
)
sys.stderr.write(result.stderr)
rows = [line.strip() for line in result.stderr.splitlines()]
counts = [
    f"{target}={rows.count(f'Checking  {target}')}"
    for target in ("bare", "legacy", "rows")
]
print("Semantic checks: " + ", ".join(counts), file=sys.stderr)
sys.exit(result.returncode)
