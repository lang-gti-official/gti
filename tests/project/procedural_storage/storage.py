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


# A cleanup whose receiver path is longer than the steps left: the
# evaluator's destroy() reports its failed read as failure 1 (being fixed
# on main), the native code the step limit it ran out of.  Until then the
# two agree on the steps and the stopping row, and differ only there.
DESTROY = "Constant destruction requires an available source body."
BOUNDED = "exceeded the compiler's bounded evaluation limit."


def waiting_line(line):
    return line.split("error[GTI-S2124]")[0] + "error[GTI-S2124]" if ": error[" in line else line

def compare(tag, body, steps, failure=0, limit=None, waiting=False):
    library.write_text(source if not body else
                       prefix + "constexpr bool probe() {\n  " + body + "\n}" + suffix)
    diagnostics = []
    for engine in ("interpreter", "aot"):
        if waiting:
            failure = 1 if engine == "interpreter" else 4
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
        if waiting:
            assert (DESTROY if engine == "interpreter" else BOUNDED) in log, log
            assert ("macro-native-failure failure=4 detail=23 " in log) == (engine == "aot"), log
        diagnostics.append([waiting_line(s) if waiting else s
                            for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert diagnostics[0] == diagnostics[1], diagnostics


compare("grow", None, 6302)
compare("bounds", push + "return data[2] == 1;", 2800, 12)
compare("heap", vector + "data.reserve(65537u64); return false;", 1651, 4)
compare("typing", vector + "data.reserve(4u64); return data.capacity() >= 4u64;",
        1651, 4, 1703)
compare("rebuild", "std::vector<int> data{}; return data.size() == 0u64;", 538, 4, 559)
compare("replacement", push + "return data[0] == 1;", 2191, limit=2253, waiting=True)
compare("past", "mut int x=0; unsafe {int* p=&x; auto q=p+1u64; return p!=q;}", 22, 5)
