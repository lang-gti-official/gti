"""Check both results and exact failure edges with expansion replay disabled."""
import os
from pathlib import Path
import subprocess
import sys


# A cleanup whose receiver path is longer than the steps left: the
# evaluator's destroy() reports its failed read as failure 1 (being fixed
# on main), the native code the step limit it ran out of.  Until then the
# two agree on the steps and the stopping row, and differ only there.
DESTROY = "Constant destruction requires an available source body."
BOUNDED = "exceeded the compiler's bounded evaluation limit."


def waiting_line(line):
    return line.split("error[GTI-S2124]")[0] + "error[GTI-S2124]" if ": error[" in line else line

def compare(tag, steps, failure=0, limit=None, stop="main.gti:2:33", waiting=False):
    records = []
    for engine in ("interpreter", "aot"):
        if waiting:
            failure = 1 if engine == "interpreter" else 4
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        output = Path(f"{tag}-{engine}").resolve()
        flags = ["--constexpr-steps", str(limit)] if limit else []
        run = subprocess.run([sys.argv[1], "main.gti", "-o", output, *flags],
                             text=True, capture_output=True, env=env, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        assert "macro-replay" not in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not output.exists() and "main.gti:2:33: error[GTI-S2124]" in log, log
            assert f"{stop}: note: Evaluation stopped here." in log, log
        else:
            assert subprocess.run([output], timeout=5).returncode == 42
        if waiting:
            assert (DESTROY if engine == "interpreter" else BOUNDED) in log, log
            assert ("macro-native-failure failure=4 detail=23 " in log) == (engine == "aot"), log
        records.append([waiting_line(line.replace(f"engine={engine}", "")
                                     .replace(f" failure={failure} ", " failure=W "))
                        if waiting else line.replace(f"engine={engine}", "")
                        for line in log.splitlines()
                        if line.startswith("macro-execution ") or ": error[" in line or ": note:" in line])
    assert records[0] == records[1], records


source = Path("library.gti")
original = source.read_text()
compare("object", 112)
source.write_text(original.replace("Box>(42)", "Box>(41)"))
compare("destructor", 88, 7, stop="library.gti:10:25")
source.write_text(original.replace(": x(x)", ": x(42 / (x - 42))"))
compare("rollback", 22, 7, stop="library.gti:7:33")


def helper(body):
    prefix = original.split("struct Box")[0]
    suffix = original[original.index("export #macro"):]
    source.write_text(prefix + "\nconstexpr int helper() { " + body + " }\n" + suffix)


helper("mut auto owner = std::make_unique<int>(41); *owner = 42; return *owner;")
compare("mutation", 104)
compare("charge", 49, 4, 69, "library.gti:6:70")
helper("auto owner = std::make_unique<int>(42); auto transferred = std::move(owner); return *transferred;")
compare("transfer", 89)
helper("mut auto owner = std::make_unique<int>(8); mut auto second = std::make_unique<int>(42); "
       "owner.swap(second); return *owner;")
compare("swap", 144)
compare("locate", 79, 5, 99)
compare("write", 80, 4, 100)
helper("std::unique_ptr<int> owner{}; return *owner;")
compare("unavailable", 3, 1)
helper("mut int i = 0; while (i < 1025) { auto owner = std::make_unique<int>(i); "
       "i = *owner + 1; } return 42;")
compare("allocation-limit", 63510, 4)


# The same source destructor must run in reverse array order and only
# for the selected payload. Both calls retain their actual projection.
def aggregate(body):
    prefix = original.split("constexpr int helper")[0]
    suffix = original[original.index("export #macro"):]
    source.write_text(prefix + "enum Choice { empty, value(Box payload) };\n"
                      + "constexpr int helper() { " + body + " }\n" + suffix)


aggregate("Box slots[2] = {Box(42), Box(42)}; return slots[1].x;")
compare("array", 99)
compare("receiver", 41, limit=61, waiting=True)
aggregate("Box slots[2] = {Box(42), Box(9)}; return 42;")
compare("reverse", 61, 7, stop="library.gti:10:25")
aggregate("Box slots[2][2] = {{Box(42), Box(42)}, {Box(42), Box(42)}}; return slots[0][0].x;")
compare("nested", 176)
aggregate("Choice item = Choice::value(Box(42)); return 42;")
compare("active", 70)
aggregate("Choice item = Choice::empty; return 42;")
compare("inactive", 43)
aggregate("Choice item = Choice::value(Box(7)); return 42;")
compare("payload-failure", 50, 7, stop="library.gti:10:25")
