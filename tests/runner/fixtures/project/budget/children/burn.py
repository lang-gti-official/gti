import subprocess
import sys

# Each child stays below RLIMIT_CPU's one-second minimum while their total
# exceeds the half-second transcript budget used by the runner self-test.
for _ in range(2):
    subprocess.run([sys.executable, "-c", "import time; start = time.process_time(); "
                    "exec('while time.process_time() - start < 0.35: pass')"],
                   check=True)
