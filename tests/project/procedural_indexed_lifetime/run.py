"""Check indexed identity, and that both engines refuse taking or relocating
a fixed-array element (one lifetime per root object) with the same failure
and charge."""
import os
from pathlib import Path
import re
import subprocess
import sys

template = Path("library.gti").read_text()
marker = "constexpr int helper() {\n  return 42;\n}"
assert template.count(marker) == 1
cases = {
    "read_index": ("mut int[2] a={1,42}; int o=9; unsafe {return std::assume_ref(&a[1],o);}", 73, False),
    "write_index": ("mut int[2] a={1,41}; mut int o=9; unsafe {std::assume_mut(&a[1],o)=42;} return a[1];", 82, False),
    "sibling": ("mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); return a[0]+n-1;}", 19, True),
    "vacant": ("mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); return a[1];}", 19, True),
    "reinit": ("mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); std::construct_at(&a[1],n); return a[1];}", 19, True),
    "stale_pointer": ("mut int[2] a={1,42}; unsafe {auto p=&a[1]; auto n=std::take_at(p); std::construct_at(&a[1],n); return *p;}", 22, True),
    "stale_reference": ("mut int[2] a={1,42}; unsafe {int& b=a[1]; auto n=std::take_at(&a[1]); return b;}", 30, True),
    "default_reinit": ("mut int[2] a={1,42}; unsafe {auto n=std::take_at(&a[1]); std::construct_at(&a[1]); return n+*(&a[1]);}", 19, True),
    "relocate": ("mut int[2] a={1,42}; mut int[2] b={7,8}; unsafe {auto n=std::take_at(&b[1]); std::relocate_owned_at(&b[1],b,&a[1],a); return b[1];}", 26, True),
    "double_take": ("mut int[2] a={1,42}; unsafe {auto p=&a[1]; auto n=std::take_at(p); return std::take_at(p);}", 22, True),
    "destroy_unused": ("mut int[2] a={1,42}; unsafe {std::destroy_at(&a[1]); return 42;}", 55, False),
    "destroy_sibling": ("mut int[2] a={1,42}; unsafe {std::destroy_at(&a[1]); return a[0]+41;}", 25, False),
    "destroy_vacant": ("mut int[2] a={1,42}; unsafe {std::destroy_at(&a[1]); return a[1];}", 25, False),
    "destroy_reinit": ("mut int[2] a={1,42}; unsafe {std::destroy_at(&a[1]); std::construct_at(&a[1],42); return a[1];}", 41, False),
    "destroy_relocate": ("mut int[2] a={1,42}; mut int[2] b={7,8}; unsafe {std::destroy_at(&b[1]); std::relocate_owned_at(&b[1],b,&a[1],a); return b[1];}", 36, False),
    "construct_live": ("mut int[2] a={1,42}; unsafe {std::construct_at(&a[1],42); return 42;}", 28, False),
    "relocate_occupied": ("mut int[2] a={1,42}; mut int[2] b={7,8}; unsafe {std::relocate_owned_at(&b[1],b,&a[1],a); return 42;}", 45, False),
}
compatible_failures = {
    "destroy_sibling": (3, 2, 2, 12),
    "destroy_vacant": (3, 2, 2, 12),
    "destroy_reinit": (3, 4, 1, 5),
    "destroy_relocate": (3, 2, 4, 19),
    "construct_live": (5, 3, 1, 5),
    "relocate_occupied": (2, 3, 1, 3),
}
for name, (body, native_steps, unsupported) in cases.items():
    failure, function, block, instruction = (
        (2, 3, 1, 2) if unsupported else compatible_failures.get(name, (0, 0, 0, 0)))
    Path("library.gti").write_text(template.replace(
        marker, "constexpr int helper() {\n  " + body + "\n}"))
    observations = {}
    diagnostics = {}
    for engine in ("interpreter", "aot"):
        executable = Path(name + "-" + engine).resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine,
                   GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1")
        result = subprocess.run([sys.argv[1], "main.gti", "-o", str(executable)],
                                capture_output=True, text=True, env=env, timeout=20)
        log = result.stderr
        request = re.findall(r"macro-request request=(\d+) producer=([0-9a-f]+)", log)
        outcome = re.findall(r"macro-outcome request=(\d+) producer=([0-9a-f]+) steps=(\d+) failure=(\d+) sealed=(\d+)", log)
        assert len(request) == len(outcome) == 1, (name, engine, log)
        assert request[0] == outcome[0][:2], (name, engine, log)
        assert "macro-replay " not in log and "macro-orc " not in log, (name, engine, log)
        assert len(re.findall(r"macro-execution engine=" + engine, log)) == 1, (name, engine, log)
        if engine == "aot":
            assert len(re.findall(r"macro-native request=" + request[0][0], log)) == 1, (name, log)
            assert "macro-run " not in log, (name, log)
            assert "entry=gti_macro_syntax_v12_" + request[0][1] in log, (name, log)
        else:
            assert "macro-native " not in log, (name, log)
        assert f"steps={native_steps} failure={failure}" in log, (name, engine, log)
        if failure:
            assert result.returncode == 65 and not executable.exists(), (name, engine, log)
            assert outcome[0][3:] == (str(failure), "0"), (name, engine, log)
            assert "error[GTI-S2124]" in log and "main.gti:3:33:" in log, (name, engine, log)
            assert (f"function={function} block={block} "
                    f"instruction={instruction}") in log, (name, engine, log)
            if unsupported:
                assert ("Constant evaluation cannot take an element or field "
                        "out of its enclosing object.") in log, (name, engine, log)
            if name == "relocate_occupied":
                assert ("Constant evaluation cannot relocate an element or "
                        "field on its own.") in log, (name, engine, log)
        else:
            assert result.returncode == 0 and outcome[0][3:] == ("0", "1"), (name, engine, log)
            assert subprocess.run([str(executable)], timeout=5).returncode == 42, (name, engine, log)
        observations[engine] = (request[0][1], outcome[0][3])
        diagnostics[engine] = [row for row in log.splitlines()
                               if ": error[" in row or ": note:" in row]
    assert observations["interpreter"] == observations["aot"], (name, observations)
    assert diagnostics["interpreter"] == diagnostics["aot"], (name, diagnostics)
