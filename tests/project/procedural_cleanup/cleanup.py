"""Exercise the implicit call edge and the live flag on the verified drop."""
import os
from pathlib import Path
import re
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

def compare(name, steps, failure, site, message, *flags, waiting=False):
    observations = []
    for engine in ("interpreter", "aot"):
        if waiting:
            failure, message = (1, DESTROY) if engine == "interpreter" else (4, BOUNDED)
        output = Path(f"{name}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", *flags, "-o", output],
                             env=env, capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if failure else 0), log
        assert f"macro-execution engine={engine} steps={steps} failure={failure} " in log, log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert len(re.findall(r"^macro-native request=\d+ calls=1 ", log, re.M)) == 1, log
            assert "macro-run " not in log and "macro-replay" not in log, log
        if failure:
            assert not output.exists() and message in log, log
            assert f"{site}: note: Evaluation stopped here." in log, log
        else:
            assert subprocess.run([output], timeout=5).returncode == 7
        if waiting and engine == "aot":
            assert "macro-native-failure failure=4 detail=23 " in log, log
        observations.append([waiting_line(line) if waiting else line for line in log.splitlines()
                             if ": note:" in line or ": error[" in line or line.startswith("help:")])
    assert observations[0] == observations[1], observations


compare("depth", 44, 4, "main.gti:2:31", "call depth exceeded", "--constexpr-depth", "2")
compare("step", 43, 4, "main.gti:2:31", "execution-step limit", "--constexpr-steps", "60")
compare("ok", 57, 0, "", "", "--constexpr-depth", "3")
guard, main = Path("guard.gti"), Path("main.gti")
original = guard.read_text()
guard.write_text(original.replace("guard{3}", "guard{-1}"))
compare("destructor", 59, 7, "guard.gti:6:63", "Division by zero")
# An earlier syntax failure stops evaluation before the failing destructor.
main.write_text(main.read_text().replace("{7}", "{7,8}"))
compare("first", 49, 5, "guard.gti:11:81", "bad execution")

# Both fields use the same destructor. The second field runs first, so
# moving the failure between fields must change the amount of charged work.
main.write_text(main.read_text().replace("{7,8}", "{7}"))
nested = original.replace("export #macro", """struct Container {
  Guard a;
  Guard b;
  constexpr Container(int n) : a(Guard(n)), b(Guard(3)) {}
};
export #macro""").replace("Guard guard", "Container guard")
guard.write_text(nested)
compare("fields", 109, 0, "", "", "--constexpr-depth", "4")
compare("field-depth", 81, 4, "main.gti:2:31", "call depth exceeded", "--constexpr-depth", "3")
for limit, steps in [(98, 80), (111, 93)]:
    compare(f"field-{limit}", steps, None, "main.gti:2:31", None,
            "--constexpr-steps", str(limit), waiting=True)
guard.write_text(nested.replace("guard{3}", "guard{-1}"))
compare("field-a", 111, 7, "guard.gti:6:63", "Division by zero")
guard.write_text(nested.replace("a(Guard(n)), b(Guard(3))", "a(Guard(3)), b(Guard(n))")
                .replace("guard{3}", "guard{-1}"))
compare("field-b", 98, 7, "guard.gti:6:63", "Division by zero")
