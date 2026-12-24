"""Exercise checked storage through ordinary library code in both engines."""
import os
from pathlib import Path
import subprocess
import sys

library = Path("library.gti")
source = library.read_text()
prefix, rest = source.split("constexpr bool probe() {")
_, suffix = rest.split("\n}", 1)
vector = "mut std::vector<int> data{}; "
push = vector + "data.push_back(1); "


# A cleanup whose receiver path is longer than the steps left (cleanup_path=True):
# both engines report the step limit, the native code as CleanupPath.
BOUNDED = "exceeded the compiler's bounded evaluation limit."


def compare(tag, body, steps, failure=0, limit=None, cleanup_path=False):
    library.write_text(source if not body else
                       prefix + "constexpr bool probe() {\n  " + body + "\n}" + suffix)
    diagnostics = []
    for engine in ("interpreter", "aot"):
        if cleanup_path:
            failure = 4
        path = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        args = ["--constexpr-steps", str(limit)] if limit else []
        result = subprocess.run([sys.argv[1], "main.gti", "-o", path, *args],
                                capture_output=True, text=True, env=env, timeout=30)
        log = result.stderr
        assert result.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not path.exists() and "error[GTI-S2124]" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        if cleanup_path:
            assert BOUNDED in log, log
            assert ("macro-native-failure failure=4 detail=23 " in log) == (engine == "aot"), log
        diagnostics.append([s
                            for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert diagnostics[0] == diagnostics[1], diagnostics


compare("grow", None, 6202)
compare("bounds", push + "return data[2] == 1;", 2750, 12)
compare("heap", vector + "data.reserve(65537u64); return false;", 1626, 4)
compare("typing", vector + "data.reserve(4u64); return data.capacity() >= 4u64;",
        1626, 4, 1731)
compare("rebuild", "std::vector<int> data{}; return data.size() == 0u64;", 538, 4, 560)
compare("replacement", push + "return data[0] == 1;", 2141, limit=2285, cleanup_path=True)
compare("past", "mut int x=0; unsafe {int* p=&x; auto q=p+1u64; return p!=q;}", 22, 5)
