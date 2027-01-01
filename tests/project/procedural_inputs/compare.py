"""Verify the package query boundary through independent compiler processes."""

import os
from pathlib import Path
import re
import subprocess
import sys

for engine in ("interpreter", "aot"):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    output = Path("program-" + engine).resolve()
    run = subprocess.run([sys.argv[1], "main.gti", "-o", output], env=env,
                         capture_output=True, text=True, timeout=30)
    log = run.stderr
    assert run.returncode == 0, log
    assert subprocess.run([output], timeout=5).returncode == 42
    assert f"macro-execution engine={engine} steps=40 failure=0" in log, log
    assert "macro-replay" not in log, log
    if engine == "aot":
        ids = re.findall(r"^macro-input request=(\d+) queries=2 observations=0 ", log, re.M)
        assert len(ids) == 1 and f"macro-native request={ids[0]} calls=1 " in log, log
        assert "macro-run " not in log, log
    else:
        assert "macro-run " in log and "macro-input " not in log, log


# A live receiver is checked before the depth test and the method body.
# Its name is available on the issued handle without additional round trips.
library = Path("library.gti")
library.write_text(library.read_text().replace(
    "auto d =", "auto n = p.name(); auto d =").replace(
    "    return std::syntax::parse",
    '    if (n != d.name()) return std::syntax::fail('
    'std::syntax::location(input, 0u64, 1u64), "wrong");\n'
    '    return std::syntax::parse'))
for engine in ("interpreter", "aot"):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    for limit in (29, 52, 100):
        run = subprocess.run([sys.argv[1], "main.gti", "--emit-mir",
                              "--constexpr-steps", str(limit)], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        if limit == 100:
            assert run.returncode == 0, log
            assert f"macro-execution engine={engine} steps=75 failure=0" in log, log
            if engine == "aot":
                assert "queries=2 observations=0" in log, log
        else:
            assert run.returncode == 65, log
            # The receiver check reports the step limit alone, as the
            # evaluator does since its receiver check stopped naming the value.
            assert "exceeded the compiler's bounded evaluation limit." in log, log
            assert "exact live value" not in log, log
            assert f"steps={limit - 20} failure=4 function=3 block=0 instruction=0" in log, log


# Refusing the bulk append of the second field preserves the remaining
# step. One more step completes the write and reaches the next dispatch.
for engine in ("interpreter", "aot"):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    for limit, steps, site in ((108, 69, 5), (109, 72, 6), (250, 139, None)):
        output = Path(f"records-{limit}-{engine}").resolve()
        run = subprocess.run([sys.argv[1], "nested.gti", "--constexpr-steps", str(limit),
                              "-o", output], env=env, capture_output=True, text=True,
                             timeout=30)
        log = run.stderr
        assert f"macro-execution engine={engine} steps={steps} " in log, log
        if engine == "aot":
            assert "macro-native " in log and "macro-run " not in log, log
        if site is None:
            assert run.returncode == 0, log
            assert subprocess.run([output], timeout=5).returncode == 42
        else:
            assert run.returncode == 65 and not output.exists(), log
            assert f"failure=4 function=0 block=1 instruction={site}" in log, log
            if limit == 108:
                assert "records.gti:13:64: note: Evaluation stopped here." in log, log


# The checked optional carries a borrowed file handle through two helpers.
# A rejected path copy costs nothing. Once admitted, projections cost one
# step each. The observation must survive a same-length edit of the input.
for mode, expected, cost in ((None, 7, 135), ("green", 42, 222), ("black", 7, 222)):
    if mode:
        Path("mode.txt").write_text(mode)
    for engine in ("interpreter", "aot"):
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
                   GTI_MACRO_DISABLE_REPLAY="1")
        output = Path(f"read-{mode}-{engine}").resolve()
        run = subprocess.run([sys.argv[1], "read.gti", "-o", output], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert run.returncode == 0, log
        assert subprocess.run([output], timeout=5).returncode == expected
        assert f"macro-execution engine={engine} steps={cost} failure=0" in log, log
        assert "macro-replay" not in log, log
        if engine == "aot":
            assert "queries=2 observations=1 " in log and "macro-run " not in log, log
            assert len(re.findall(r"^macro-native request=\d+ calls=1 ", log, re.M)) == 1, log

for limit, cost, site in ((40, 26, (3, 1, 3)), (63, 49, (0, 1, 2)),
                          (130, 115, (8, 3, 3)),
                          (131, 117, (8, 3, 3)), (132, 118, (8, 3, 3))):
    diagnostics = []
    for engine in ("interpreter", "aot"):
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
                   GTI_MACRO_DISABLE_REPLAY="1")
        run = subprocess.run([sys.argv[1], "read.gti", "--emit-mir",
                              "--constexpr-steps", str(limit)], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert run.returncode == 65, log
        function, block, instruction = site
        assert (f"macro-execution engine={engine} steps={cost} failure=4 "
                f"function={function} block={block} instruction={instruction}") in log, log
        assert "read.gti:3:31: note: Evaluation stopped here." in log, log
        if limit == 40:
            assert "Procedural constexpr-steps limit exceeded." in log, log
        diagnostics.append([line for line in log.splitlines() if not line.startswith("macro-")])
    assert diagnostics[0] == diagnostics[1], diagnostics


# An invocation that takes the layout branch materializes the table once.
# A negative index is rejected during location, before reading the value.
Path("table.gti").write_text("""import "table_macro.gti";
int main(){return probe!({3}) + probe!({4,5}) - 7;}
""")
definition = """export module table_macro;
import std.syntax;
import std.memory;
constexpr int table[3] = {3,5,7};
constexpr int read(int i) {return table[i];}
export #macro(proc) std::syntax::expr probe(std::syntax::tokens input) {
    if (std::syntax::size(input) > 3u64) {
        if (std::layout_of<int>().bytes != 4u64 || read(1) != 5)
            return std::syntax::fail(std::syntax::location(input,1u64,2u64), "bad layout");
    }
    return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
"""
for condition, steps, error in (("read(1) != 5 || read(0) != 3", 110, False),
                                 ("read(3) != 5", 57, True),
                                 ("read(-1) != 5", 58, True)):
    Path("table_macro.gti").write_text(definition.replace("read(1) != 5", condition))
    for engine in ("interpreter", "aot"):
        output = Path(f"table-{steps}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
                   GTI_MACRO_DISABLE_REPLAY="1")
        run = subprocess.run([sys.argv[1], "table.gti", "-o", output], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if error else 0), log
        assert re.findall(fr"^macro-execution engine={engine} steps=(\d+) failure=(\d+)",
                          log, re.M) == [("31", "0"), (str(steps), "5" if error else "0")], log
        if engine == "aot":
            assert log.count("macro-native ") == 2 and "macro-run " not in log, log
        if error:
            assert not output.exists() and "failure=5 function=3 block=1 instruction=2" in log, log
            assert "table_macro.gti:5:40: note: Evaluation stopped here." in log, log
        else:
            assert subprocess.run([output], timeout=5).returncode == 0
