"""Compare raw object storage against independent interpreter execution."""
import os
from pathlib import Path
import re
import subprocess
import sys

source = Path("library.gti").read_text()
start, tail = source.split("constexpr int helper() {", 1)
_, end = tail.split("\n}", 1)
cases = [('rmvec', 'mut std::vector<int> v{}; v.push_back(42); mut std::vector<int> b{}; b.push_back(7); unsafe {auto p=&v[0]; auto q=&b[0]; auto n=std::take_at(q); std::relocate_owned_at(q,b,p,v); std::initialize_owned_at(p,v,n); return *q;}', 6773, 0, 0, 0, 0), ('rloan', 'mut int a=42; mut int& b=a; unsafe { return std::take_at(&b);}', 50, 0, 0, 0, 0), ('raddr', 'mut std::vector<int> v{}; v.push_back(42); unsafe {auto p=&v[0]; auto q=&v[0]; if(p!=q) return 1; return *q;}', 3594, 0, 0, 0, 0), ('init', 'mut int a=42; mut int o=1; unsafe { auto p=&a; int z=std::take_at(p); std::initialize_owned_at(p,o,z); return *p;}', 35, 3, 4, 1, 3), ('rover', 'mut int a=42; mut int o=1; unsafe {std::initialize_owned_at(&a,o,22); return a;}', 22, 5, 3, 1, 3), ('rtwo', 'mut int a=42; mut int b=2; mut int x=1; mut int y=2; unsafe {std::relocate_owned_at(&b,x,&a,y); return b;}', 33, 5, 3, 1, 3), ('rnull', 'unsafe {int* p=nullptr; return std::take_at(p);}', 11, 3, 3, 1, 2), ('rdup', 'mut std::vector<int> v{}; v.push_back(42); unsafe {auto p=&v[0]; auto n=std::take_at(p); return std::take_at(p);}', 2954, 3, 5, 1, 2), ('rconst', 'mut int a=42; int owner=0; unsafe {auto p=&a; auto k=std::take_at(p); return std::assume_ref(p,owner);}', 31, 3, 4, 1, 2), ('rdead', 'mut int a=42; unsafe {auto n=std::take_at(&a); return a;}', 17, 3, 2, 1, 9), ('rreborrow', 'mut int a=42; unsafe {auto n=std::take_at(&a); return std::take_at(&a);}', 23, 3, 3, 1, 2)]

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
