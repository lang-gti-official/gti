"""Compare raw object storage against independent interpreter execution."""
import os
from pathlib import Path
import re
import subprocess
import sys

source = Path("library.gti").read_text()
start, tail = source.split("constexpr int helper() {", 1)
_, end = tail.split("\n}", 1)
cases = [('rawzero', 'mut int a=1; unsafe {auto p=&a; auto n=std::take_at(p); std::construct_at(p); return *p+42;}', 27, 3, 4, 1, 3), ('rborrowdead', 'mut std::vector<int> v{}; v.push_back(42); unsafe {auto p=&v[0]; int& b=v[0]; auto n=std::take_at(p); return b;}', 3119, 3, 2, 8, 24), ('rdefbad', 'mut std::vector<int> v{}; v.push_back(42); unsafe {auto p=&v[0]; std::construct_at(p); return *p;}', 2895, 5, 5, 1, 3), ('rvecstale', 'mut std::vector<int> v{}; v.push_back(42); unsafe {auto p=&v[0]; int& b=v[0]; auto n=std::take_at(p); std::construct_at(p,n); return b;}', 3139, 3, 2, 8, 30), ('rrefr', 'mut int a=42; unsafe {auto p=&a; int& b=a; auto n=std::take_at(p); return b;}', 24, 3, 2, 1, 15), ('rreloan', 'mut int a=42; unsafe {auto p=&a; mut int& b=a; auto n=std::take_at(&b); return a;}', 26, 3, 2, 1, 16), ('rvoid', 'mut int a=42; unsafe {auto p=&a; std::destroy_at(p); return a;}', 19, 3, 2, 1, 11), ('rrestore', 'mut int a=42; unsafe {auto p=&a; auto n=std::take_at(p); std::construct_at(&a, n); return *p;}', 43, 3, 2, 1, 19)]

for name, body, steps, failure, function, block, instruction in cases:
    Path("library.gti").write_text(
        start + "constexpr int helper() {\n  " + body + "\n}" + end)
    diagnostics = []
    for engine in ("interpreter", "aot"):
        output = Path(name + "-" + engine).resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine,
                   GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1")
        result = subprocess.run([sys.argv[1], "main.gti", "-o", str(output)],
                                capture_output=True, text=True, env=env,
                                timeout=20)
        log = result.stderr
        expected = (f"steps={steps} failure={failure} function={function} "
                    f"block={block} instruction={instruction}")
        assert result.returncode == (65 if failure else 0), (name, engine, log)
        assert expected in log, (name, engine, expected, log)
        assert log.count("macro-request ") == 1 and log.count("macro-outcome ") == 1, (name, engine, log)
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, (name, log)
        if failure:
            assert not output.exists() and "error[GTI-S2124]" in log, (name, engine, log)
        else:
            assert subprocess.run([str(output)], timeout=5).returncode == 42, (name, engine, log)
        diagnostics.append([row for row in log.splitlines()
                            if ": error[" in row or ": note:" in row])
    assert diagnostics[0] == diagnostics[1], (name, diagnostics)
