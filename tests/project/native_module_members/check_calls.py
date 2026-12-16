"""Each of the two overloads and two free functions must call its native entry."""
from pathlib import Path
import re
import subprocess
import sys

if sys.argv[1] == "--scalar":
    # A default-constructed plain record retains the existing native value ABI.
    bundle = Path(sys.argv[2]).read_bytes()
    assert b"__gtilib_callable_v4_" in bundle and b"gti.module-native.1" not in bundle
    sys.exit(0)

assembly = subprocess.check_output(["objdump", "-d", sys.argv[1]], text=True)
# A release toolchain can also supply native calls from the standard library.
# Require the four exact entries exported by this fixture on both Mach-O and ELF.
entry = r"__gtilib_module_v1_[0-9a-f]{64}"
exports = {name.decode() for name in re.findall(entry.encode(), Path("readings.gtilib").read_bytes())}
calls = set(re.findall(rf"\s(?:bl?|callq?|jmpq?)\s+[^<\n]*<_?({entry})>", assembly))
assert len(exports) == 4, f"expected four distinct readings entries, found {len(exports)}"
assert exports <= calls, f"missing native calls to {sorted(exports - calls)}"
