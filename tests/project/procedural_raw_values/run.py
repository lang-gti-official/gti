"""Compare raw object storage against independent interpreter execution."""
import os
from pathlib import Path
import re
import subprocess
import sys

source = Path("library.gti").read_text()
start, tail = source.split("constexpr int helper() {", 1)
_, end = tail.split("\n}", 1)
cases = [('rawget', 'mut int a=42; int owner=22; unsafe { return std::assume_ref(&a,owner); }', 56, 0, 0, 0, 0), ('rawmut', 'mut int a=41; mut int owner=22; unsafe { std::assume_mut(&a,owner)=42; } return a;', 59, 0, 0, 0, 0), ('take', 'mut int a=42; unsafe {return std::take_at(&a);}', 45, 0, 0, 0, 0), ('rtakevec', 'mut std::vector<int> v{}; v.push_back(42); unsafe { auto p=&v[0]; auto n=std::take_at(p); std::construct_at(p,n); return n;}', 3341, 0, 0, 0, 0), ('rdef', 'mut std::vector<int> v{}; v.push_back(42); unsafe {auto p=&v[0]; auto n=std::take_at(p); std::construct_at(p); return *p+n;}', 3339, 0, 0, 0, 0), ('rarr', 'mut int[2] a={1,42}; int owner=9; unsafe {return std::assume_ref(&a[1],owner);}', 73, 0, 0, 0, 0), ('rarrmut', 'mut int[2] a={1,41}; mut int owner=9; unsafe {std::assume_mut(&a[1],owner)=42;} return a[1];', 82, 0, 0, 0, 0), ('rreset', 'mut int a=42; unsafe {auto n=std::take_at(&a); std::construct_at(&a, n); return a;}', 69, 0, 0, 0, 0), ('rreset2', 'mut int a=42; unsafe {auto n=std::take_at(&a); a=n; return a;}', 51, 0, 0, 0, 0), ('rlocalvec', 'mut std::vector<int> v{}; v.push_back(42); mut int x=42; mut int o=5; unsafe {auto p=&v[0]; auto n=std::take_at(p); std::relocate_owned_at(p,v,&x,o); return *p;}', 3364, 0, 0, 0, 0), ('rtrans', 'mut int a=42; unsafe {auto p=&a; mut int o=3; auto n=std::take_at(p); std::initialize_owned_at(&a,o,n); return a;}', 72, 0, 0, 0, 0)]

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
