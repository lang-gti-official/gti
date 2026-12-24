"""A stored reference retains the path to the field in the original owner."""
import os
from pathlib import Path
import subprocess
import sys


def run(engine, limit, expected, stop, wrong_type=False):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    output = Path(f"{engine}-{limit}-{expected}").resolve()
    args = ["--constexpr-steps", str(limit)] if limit else []
    result = subprocess.run([sys.argv[1], "main.gti", "-o", output, *args],
                            capture_output=True, text=True, env=env, timeout=30)
    log = result.stderr
    failure = 5 if wrong_type else 4 if limit else 0
    assert result.returncode == (65 if failure else 0), log
    assert f"steps={expected} failure={failure} sealed={int(not failure)}" in log, log
    assert "macro-replay" not in log, log
    if engine == "aot":
        assert log.count("macro-native ") == 1 and "macro-run " not in log, log
    if wrong_type:
        assert not output.exists(), log
        assert "Constant restoration requires the exact original referent type." in log, log
        assert "main.gti:2:31: note: Evaluation stopped here." in log, log
    elif limit:
        assert not output.exists(), log
        assert f"library.gti:{stop}: note: Evaluation stopped here." in log, log
    else:
        assert subprocess.run([output], timeout=5).returncode == 42
    return [line.replace(f"engine={engine}", "") for line in log.splitlines()
            if line.startswith("macro-execution ") or ": error[" in line or ": note:" in line]


for case in [(61, 41, "15:44"), (94, 73, "16:46"), (None, 119, None)]:
    reference = run("interpreter", *case)
    native = run("aot", *case)
    assert reference == native, (reference, native)

# Both a copied field and a forwarded erased reference must keep the
# original selection after the caller changes the index.
source = Path("erased.gti").read_text()
for wrong, expected in [(False, 240), (True, 187)]:
    text = source.replace("std::restore_ref<int>(hidden)",
                          "int(std::restore_ref<uint32_t>(hidden))") if wrong else source
    Path("library.gti").write_text(text)
    reference = run("interpreter", None, expected, None, wrong)
    native = run("aot", None, expected, None, wrong)
    assert reference == native, (reference, native)
