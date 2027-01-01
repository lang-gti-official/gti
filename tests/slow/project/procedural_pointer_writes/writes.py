"""Differential coverage for writes through a raw pointer in native macros:
a member, a nested member, an element below the referent, compound
assignments, and every lifetime event that ends or keeps the referent."""
import os
from pathlib import Path
import re
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "mut Box b{}; unsafe { Box* p=&b; p->z=42; } return b.z==42;"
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
            else:
                assert "outside the procedural constant-execution profile" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert record or diagnostics[0] == diagnostics[1], diagnostics


compare("member", body, 95)
compare("member-limit", body, 50, 4, "--constexpr-steps", "70")
compare("nested", "mut Outer o{}; unsafe { Box* p=&o.bs[1]; p->v[2]=42; } return o.bs[1].v[2]==42;", 247)
compare("element", "mut Outer o{}; int k=id(2); unsafe { Outer* p=&o; p->in.v[k]+=2; } return o.in.v[2]==42;", 250)
compare("method", "mut Outer o{}; unsafe { Box* p=&o.in; p->set(40); p->z+=2; } return o.in.z==42;", 256)
compare("compound-overflow", "mut Box b{}; unsafe { Box* p=&b; p->z+=2147483647; } return b.z==42;", 52, 6)
compare("past", "mut Outer o{}; int k=id(3); unsafe { Outer* p=&o; p->bs[1].v[k]=42; } return o.a==42;", 193, 5)
compare("dead", "mut Box t{}; mut Box* p=&t; if (t.z==7) { mut Box b{}; unsafe { p=&b; } } unsafe { p->v[1]=42; } return t.z==42;", 97, 3)
compare("moved", "mut Text s{}; mut Text* p=nullptr; unsafe { p=&s; } Text m=std::move(s); unsafe { p->z=42; } return m.z==42;", 287, 3)
compare("reassigned", "mut Text s{}; mut Text* p=nullptr; unsafe { p=&s; } s=Text(); unsafe { p->z+=35; } return s.z==42;", 1273)
compare("released", "mut std::unique_ptr<Outer> h=std::make_unique<Outer>(); mut Outer* p=nullptr; unsafe { p=&(*h); } h=std::make_unique<Outer>(); unsafe { p->in.z=42; } return h->a==42;", 420, 3)
compare("reallocated", "mut std::vector<Box> w{}; w.push_back(Box()); mut Box* p=nullptr; unsafe { p=&w[0u64]; } w.push_back(Box()); w.push_back(Box()); unsafe { p->z=42; } return w[0u64].z==42;", 8117, 3)
library.write_text(original)

# A write through an index below the referent: the index resolves the
# pointer, then the parts below it are located. An index or pointer that
# fails refunds the parts the write charged, as the pointer's own does.
compare("index", "mut Box[3] a={Box(), Box(), Box()}; int k=id(2); unsafe { Box* p=&a[0]; p[k].z=40; p[k].v[1]+=21; p[1].z=2; } return a[2].z+a[1].z==42 && a[2].v[1]==42;", 248)
compare("index-negative", "mut Box[3] a={Box(), Box(), Box()}; int k=id(-1); unsafe { Box* p=&a[0]; p[k].v[1]+=1; } return true;", 125, 5)
compare("index-null", "int k=id(1); unsafe { Box* p=nullptr; p[k].z=42; } return true;", 29, 3)
compare("index-plain", "mut Box b{}; int k=id(1); unsafe { Box* p=&b; p[k].z=42; } return true;", 60, 5)
# The parts below an index are charged only once the pointer resolves:
# a released allocation or a negative index charges none of them.
compare("index-released", "mut std::vector<Box> w{}; w.push_back(Box()); int k=id(0); mut Box* p=nullptr; unsafe { p=&w[0u64]; } w.push_back(Box()); w.push_back(Box()); unsafe { p[k].z=42; } return true;", 8127, 3)
compare("index-negative-nested", "mut Box[3] a={Box(), Box(), Box()}; int k=id(-1); unsafe { Box* p=&a[1]; p[k].v[k]=1; } return true;", 128, 5)

# The address of a part of a pointer's referent in a vacant slot: forming it
# checks no lifetime, and a use then finds the object missing.
vacant = "mut std::vector<Box> w{}; w.push_back(Box()); w.push_back(Box()); unsafe { Box* p=&w[std::size_t(1)]; w.pop_back(); "
compare("vacant-form", vacant + "int* q=&p->v[1]; int* r=&p->z; return q!=nullptr && r!=nullptr; }", 6184)
compare("vacant-use", vacant + "int* q=&p->z; return *q==7; }", 5743, 3)

# The address of the referent itself (&*p, &p[i]) is the pointer the access
# resolves: an element pointer stays one of its array, and forming it checks
# the pointer as an access does, but not the object's lifetime.
compare("referent-address", "mut Box b{}; unsafe { Box* p=&b; Box* q=&*p; q->z=42; return q==p && b.z==42; }", 108)
compare("referent-address-index", "mut Box[3] a = {Box(), Box(), Box()}; unsafe { Box* p=&a[0]; Box* q=&p[2]; Box* r=&*q; r->z=42; return r-p==2 && a[2].z==42; }", 188)
compare("referent-address-past", "mut Box[3] a = {Box(), Box(), Box()}; unsafe { Box* p=&a[0]; Box* q=&p[3]; return q!=nullptr; }", 113, 5)
compare("referent-address-null", "unsafe { Box* p=nullptr; Box* q=&*p; return q!=nullptr; }", 18, 3)
compare("referent-address-vacant", vacant + "Box* q=&*p; return q!=nullptr; }", 6166)
