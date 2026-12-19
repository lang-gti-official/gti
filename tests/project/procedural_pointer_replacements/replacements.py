"""Differential coverage for replacing a part of a pointer's referent that
needs cleanup in native macros: a string, an owner and a destructor, and the
null, released and moved referents the cleanup's check fails."""
import os
from pathlib import Path
import re
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "mut Own w{}; unsafe { Own* p=&w; p->e=Ends(p->e.a+39); } return w.e.a==42;"
record = os.environ.get("RECORD")


def compare(tag, code, steps, failure=0, *args):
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
                assert "exceeded the compiler's bounded evaluation limit" in log, log
            elif failure == 5:
                assert "could not be evaluated during compilation" in log, log
            elif failure == 6:
                assert "Integer overflow occurred" in log, log
            elif failure == 1:
                assert "Constant destruction requires an available source body" in log, log
            else:
                assert "outside the procedural constant-execution profile" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert record or diagnostics[0] == diagnostics[1], diagnostics


# Replacing a part of the referent that needs cleanup: the cleanup projects
# from the referent's designator and checks the replaced object, which a null
# or released pointer, or a moved referent, fails.
compare("replace-string", "mut Text t{}; unsafe { Text* p=&t; p->s=std::string(\"abc\"); } return t.s.size()==3;", 4392)
compare("replace-string-index", "mut Text[2] a = {Text(), Text()}; int k=id(1); unsafe { Text* p=&a[0]; p[k].s=std::string(\"ab\"); } return a[1].s.size()==2;", 5094)
compare("replace-owner", "mut Own w{}; unsafe { Own* p=&w; p->o=std::make_unique<int>(9); p->o=std::make_unique<int>(8); } return *w.o==8;", 247)
compare("replace-destructor", "mut Own w{}; unsafe { Own* p=&w; p->e=Ends(p->e.a+5); } return w.e.a==8;", 190)
compare("replace-null", "unsafe { Own* p=nullptr; p->e=Ends(8); } return true;", 31, 3)
released = "mut std::vector<Own> v{}; v.push_back(Own()); mut Own* p=nullptr; unsafe { p=&v[std::size_t(0)]; } v.push_back(Own()); v.push_back(Own()); "
compare("replace-released", released + "unsafe { p->o=std::make_unique<int>(1); } return true;", 8160, 3)
# A moved referent: the replaced string's cleanup reads its receiver first,
# which fails there (not as a missing destructor body).
compare("replace-moved", "mut Text t{}; mut Text* p=nullptr; unsafe { p=&t; } Text m=std::move(t); unsafe { p->s=std::string(\"x\"); } return true;", 2797, 3)
