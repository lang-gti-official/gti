"""Differential coverage for calls through a raw pointer in native macros: a
text view's length and a mutating method, on every kind of referent and
after every lifetime event that ends or keeps it."""
import os
from pathlib import Path
import re
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "std::string_view s = \"abcd\"; return len(&s) == 4;"
record = os.environ.get("RECORD")


def compare(tag, code, steps, failure=0, *args, text=None):
    library.write_text(original.replace(body, code))
    diagnostics = []
    for engine in ("interpreter", "aot"):
        path = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", "-o", path, *args],
                             capture_output=True, text=True, env=env, timeout=60)
        log = run.stderr
        if record:
            print(tag, engine, re.findall(r"steps=\d+ failure=\d+", log)[:1], flush=True)
            continue
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not path.exists() and "Evaluation stopped here." in log, log
            if failure == 4:
                # A limit reached below the macro's own frame names the step
                # limit itself, in both engines.
                assert (text or "exceeded the compiler's bounded evaluation limit") in log, log
            elif failure == 5:
                assert "could not be evaluated during compilation" in log, log
            elif failure == 6:
                assert "Integer overflow occurred" in log, log
            else:
                assert "outside the procedural constant-execution profile" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert record or diagnostics[0] == diagnostics[1], diagnostics


compare("length", body, 75)
compare("length-limit", body, 41, 4, "--constexpr-steps", "60",
        text="Constant MIR execution-step limit exceeded.")
compare("empty", "std::string_view s = \"\"; return len(&s) == 100;", 75)
compare("member-length", "std::string_view[3] a = {\"a\", \"bb\", \"ccc\"}; W[2] w = {W(), W()}; return len(&a[2]) + wl(&w[1]) == 8;", 188)
compare("heap-length", "mut std::unique_ptr<W> o = std::make_unique<W>(); return wl(&*o) == 5;", 149)
compare("released-length", "mut std::unique_ptr<W> o = std::make_unique<W>(); mut W* p = &*o; o = std::make_unique<W>(); return wl(p) == 5;", 176, 3)
compare("popped-length", "mut std::vector<W> v{}; v.push_back(W()); v.push_back(W()); mut W* p = &v[1u64]; v.pop_back(); return wl(p) == 5;", 5875, 3)
compare("method", "mut W w{}; return bump(&w, 3) + w.n == 17;", 176)
compare("method-item", "mut std::vector<W> v{}; v.push_back(W()); v.push_back(W()); return bump(&v[1u64], 2) + v[1u64].n == 14;", 6464)
compare("method-overflow", "mut W w{}; return bump(&w, 2147483647) == 0;", 79, 6)
compare("method-moved", "mut W w{}; mut W* p = &w; W z = std::move(w); return bump(p, 1) == 0;", 68, 3)
compare("method-released", "mut std::unique_ptr<W> o = std::make_unique<W>(); mut W* p = &*o; o = std::make_unique<W>(); return bump(p, 1) == 0;", 179, 3)
compare("method-reassigned", "mut W w{}; mut W* p = &w; w = W(); return bump(p, 1) + w.n == 11;", 218)
library.write_text(original)
# An operator called on a member of the referent borrows its receiver as a
# call input does, which charges the referent's path once: for an element
# referent too.
compare("operator-element", "mut Oa[2] k = {Oa(), Oa()}; mut Oa* p = &k[1]; unsafe { return p->e == k[0].e; }", 133)
compare("operator-local", "mut Oa k{}; mut Oa j{}; mut Oa* p = &k; unsafe { return p->e == j.e; }", 124)
