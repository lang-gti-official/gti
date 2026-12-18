"""Differential coverage for native local pointer resolution and frame exit."""
import os
from pathlib import Path
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "mut int z=42; unsafe { return read(&z)==42; }"
write = "mut int n=41; unsafe { int* p=&n; *p=42; } return n==42;"


def compare(tag, code, steps, failure=0, *args):
    library.write_text(original.replace(body, code))
    diagnostics = []
    for engine in ("interpreter", "aot"):
        path = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", "-o", path, *args],
                             capture_output=True, text=True, env=env, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not path.exists() and "Evaluation stopped here." in log, log
            if failure == 4:
                # The evaluator words the limit by where it falls; both
                # engines' diagnostics are compared below.
                assert ("Constant MIR execution-step limit exceeded." in log or
                        "Procedural constexpr-steps limit exceeded." in log), log
            elif failure == 5:
                assert "could not be evaluated during compilation" in log, log
            elif failure == 1:
                assert "Constant destruction requires an available source body." in log, log
            else:
                assert "outside the procedural constant-execution profile" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert diagnostics[0] == diagnostics[1], diagnostics


compare("write", write, 60)
compare("form", write, 16, 4, "--constexpr-steps", "36")
compare("null", "unsafe { int* p=nullptr; return *p==42; }", 18, 3)
compare("identity", "mut int n=3; unsafe { int* p=&n; return p==&n; }", 56)
compare("distinct", "mut int n=1; mut int m=1; unsafe { return &n != &m; }", 56)
compare("stale", "int* p=stale(); int* q=stale(); return read(p)==12;", 39, 3)
compare("stale-equality", "int* p=stale(); return p==p;", 25, 5)
compare("null-check", "int* p=stale(); return p!=nullptr;", 58)
compare("live", body, 60)

# A fixed-array designator can travel across calls. A one-past endpoint
# supports subtraction, while a load requires an actual element.
compare("index", "mut int xs[3]={20,21,42}; unsafe { auto p=&xs[0]; return p[2]==42; }", 69)
compare("write-array", "mut int xs[3]={20,21,40}; unsafe { auto p=&xs[0]; *(p+2)=42; } return xs[2]==42;", 81)
compare("range", "mut int xs[3]={20,21,42}; unsafe { auto p=&xs[0]; auto q=p+3; return q-p==3 && p-q == -3 && q-1==&xs[2] && *(q-1)==42; }", 109)
compare("one-past", "mut int xs[3]={20,21,42}; unsafe { auto p=&xs[0]; return *(p+3)==42; }", 34, 5)
compare("different", "mut int xs[2]={1,2}; mut int ys[2]={1,2}; unsafe { return &xs[0]-&ys[0]==0; }", 37, 5)
compare("read-through", "mut int xs[3]={20,21,42}; unsafe { return read(&xs[1]+1)==42; }", 73)
compare("negative", "mut int xs[3]={20,21,42}; int n=-1; unsafe { auto p=&xs[n]; return p!=nullptr; }", 29, 5)
compare("past", "mut int xs[3]={20,21,42}; unsafe { auto p=&xs[0]; return (p+4)!=nullptr; }", 31, 5)
# A runtime index forms an element address only within the array, as a
# constant index does; only pointer arithmetic reaches the endpoint.
compare("index-back", "mut int xs[3]={20,42,7}; int i=2; unsafe { auto p=&xs[i]; return *(p-1)==42; }", 74)
compare("index-compare", "mut int xs[3]={20,21,42}; int i=2; unsafe { return &xs[i]==&xs[0]+2 && &xs[i]-&xs[0]==2; }", 88)
compare("index-end", "mut int xs[3]={20,21,42}; int i=3; unsafe { auto p=&xs[i]; return p!=nullptr; }", 27, 5)
compare("index-unsigned-end", "mut int xs[3]={20,21,42}; uint64 i=3u64; unsafe { auto p=&xs[i]; return p!=nullptr; }", 27, 5)
# Only the nested helper takes an address. Static backing must survive
# that frame and be retired by the request root.
original = original.replace("constexpr int* stale", "constexpr int values[3]={20,21,42};\nconstexpr int* stale")
compare("static", "unsafe { auto p=&values[0]; return *(p+2)==42; }", 67)
# An address of an element or field nested inside an aggregate is formed
# directly, as through a reference: an element of an array that is itself
# an element or a field keeps its array, and its index is bounds-checked.
original = original.replace("constexpr int* stale", "class Box { public: mut int z = 7; mut int v[3] = {20,21,42}; constexpr Box() {} constexpr int get() { return this.v[2]; } };\nclass Outer { public: mut int a = 1; mut Box in{}; constexpr Outer() {} };\nconstexpr int boxed(Box& b) { return b.v[2]; }\nconstexpr int* stale")
compare("nested-element", "mut int m[2][3]={{1,2,3},{4,5,42}}; unsafe { auto p=&m[1][0]; return *(p+2)==42 && &m[1][2]-p==2; }", 109)
compare("field-element", "mut Box b{}; int i=2; unsafe { return &b.v[i]==&b.v[0]+2 && *&b.v[i]==42; }", 115)
compare("element-field", "mut Box bs[2]={Box(), Box()}; int i=1; unsafe { int* p=&bs[i].z; *p=42; } return bs[1].z==42;", 143)
compare("field-element-end", "mut Box b{}; int i=3; unsafe { auto p=&b.v[i]; return p!=nullptr; }", 49, 5)

# A pointer's referent named whole or by a part: a reference bound to it,
# a call or method on it, an element past its member array, and a dead
# referent, which fails where the evaluator finds it.
compare("bound-referent", "mut Box b{}; unsafe { Box* p=&b; Box& r=*p; return r.v[2]==42; }", 101)
compare("call-referent", "mut Box b{}; unsafe { Box* p=&b; return boxed(*p)==42; }", 106)
compare("method-referent", "mut Box b{}; unsafe { Box* p=&b; return (*p).get()==42; }", 105)
compare("part-referent", "mut Outer o{}; unsafe { Outer* p=&o; return boxed(p->in)==42; }", 139)
compare("past-referent", "mut Box b{}; int k=3; unsafe { Box* p=&b; return (*p).v[k]==42; }", 57, 5)
compare("dead-referent", "mut Outer t{}; mut Outer* p=&t; if (t.a==1) { mut Outer o{}; unsafe { p=&o; } } unsafe { return boxed(p->in)==42; }", 146, 3)

# An object its owner destroyed: a member read or a part borrow through a
# pointer into it fails right after the dereference's own step.
original = original.replace("import std.syntax;", "import std.syntax;\nimport std.memory;")
compare("released-member", "mut Outer t{}; mut Outer* p=&t; if (t.a==1) { mut std::unique_ptr<Outer> h=std::make_unique<Outer>(); unsafe { p=&(*h); } } unsafe { return p->a==42; }", 191, 3)
compare("released-part", "mut Outer t{}; mut Outer* p=&t; if (t.a==1) { mut std::unique_ptr<Outer> h=std::make_unique<Outer>(); unsafe { p=&(*h); } } unsafe { return boxed(p->in)==42; }", 191, 3)
# A class element named through p[i] or *p: the indexed pointer is formed
# as the access forms it, a part borrow charges the element's own path, and
# an index past the array fails at the index before any member is selected.
compare("index-referent", "mut Box[2] a = {Box(), Box()}; unsafe { mut Box* p=&a[0]; Box& r=p[1]; return r.get()==42; }", 157)
compare("index-part", "mut Outer[2] a = {Outer(), Outer()}; unsafe { mut Outer* p=&a[0]; return boxed(p[1].in)==42; }", 205)
compare("element-part", "mut Outer[2] a = {Outer(), Outer()}; unsafe { mut Outer* p=&a[1]; return boxed((*p).in)==42; }", 204)
compare("index-part-past", "mut Outer[2] a = {Outer(), Outer()}; int k=a[0].a+1; unsafe { mut Outer* p=&a[0]; return boxed(p[k].in)==42; }", 147, 5)
compare("index-member-past", "mut Outer[2] a = {Outer(), Outer()}; int k=a[0].a+2; unsafe { mut Outer* p=&a[0]; return p[k].in.z==42; }", 147, 5)
# A part of *p where p was formed through fields and elements: the part
# borrow reads the referent along its whole path (1, 2 and 4 selections),
# including when the step limit falls inside it.
original = original.replace("constexpr int* stale", "class Ps { public: mut int a = 1; mut int b = 42; constexpr Ps() {} };\nclass Pm { public: mut Ps s{}; mut Ps[2] e = {Ps(), Ps()}; constexpr Pm() {} };\nclass Pt { public: mut Pm m{}; mut Pm[2] n = {Pm(), Pm()}; constexpr Pt() {} };\nconstexpr int pass(int& r) { return r; }\nconstexpr int* stale")
compare("depth1-field", "mut Pm m{}; unsafe { mut Ps* p=&m.s; mut int& r=p->b; return r==42; }", 163)
compare("depth2-fields", "mut Pt t{}; unsafe { mut Ps* p=&t.m.s; mut int& r=p->b; return r==42; }", 417)
compare("depth2-element", "mut Pm m{}; unsafe { mut Ps* p=&m.e[1]; mut int& r=p->b; return r==42; }", 171)
compare("depth4", "mut Pt t{}; unsafe { mut Ps* p=&t.n[1].e[1]; mut int& r=p->b; return r==42; }", 439)
compare("depth4-call", "mut Pt t{}; unsafe { mut Ps* p=&t.n[1].e[1]; return pass(p->b)==42; }", 441)
for limit, steps in ((450, 430), (454, 435), (458, 439)):
    compare(f"depth4-limit-{limit}", "mut Pt t{}; unsafe { mut Ps* p=&t.n[1].e[1]; mut int& r=p->b; return r==42; }", steps, 4, "--constexpr-steps", str(limit))
for limit, steps in ((452, 432), (456, 437), (460, 441)):
    compare(f"depth4-call-limit-{limit}", "mut Pt t{}; unsafe { mut Ps* p=&t.n[1].e[1]; return pass(p->b)==42; }", steps, 4, "--constexpr-steps", str(limit))
# Replacing a whole *p whose type needs cleanup: the old value's cleanup
# reads it first (an owner's value, a destructor's receiver), and that read
# fails where the object the pointer names had ended.
original = original.replace("constexpr int* stale", "class Rh { public: mut std::unique_ptr<int> o; constexpr Rh(int k) : o(std::make_unique<int>(k)) {} };\nclass Re { public: mut int z = 4; constexpr Re(int k) : z(k) {} ~Re() { z = 0; } };\nconstexpr int* stale")
compare("replace-ended-owner", "mut Rh t = Rh(2); mut Rh* p = &t; if (t.o != nullptr) { mut Rh s = Rh(1); unsafe { p = &s; } } unsafe { *p = Rh(42); } return true;", 189, 3)
compare("replace-ended-unique", "mut std::unique_ptr<int> t = std::make_unique<int>(2); mut std::unique_ptr<int>* p = &t; if (t != nullptr) { mut std::unique_ptr<int> s = std::make_unique<int>(1); unsafe { p = &s; } } unsafe { *p = std::make_unique<int>(42); } return true;", 136, 3)
compare("replace-ended-destructor", "mut Re t = Re(2); mut Re* p = &t; if (t.z == 2) { mut Re s = Re(1); unsafe { p = &s; } } unsafe { *p = Re(42); } return true;", 86, 1)
compare("replace-live-owner", "mut Rh t = Rh(2); unsafe { mut Rh* p = &t; *p = Rh(42); } unsafe { return *t.o == 42; }", 181)
# A raw access's own checks, ordered as the evaluator locates the place: a
# class passed by value from *p writes no destination of its own; a null
# pointer fails before any member is selected, also under an index guard;
# an index past a dead local's array fails at the index (one past the end
# too, for an access); a negative index below the referent fails while
# locating, before the referent's path is read.
original = original.replace("constexpr int* stale", "constexpr int take(Ps x) { return x.b; }\nconstexpr int* stale")
compare("by-value-argument", "mut Ps s{}; unsafe { mut Ps* p = &s; return take(*p) == 42; }", 85)
compare("null-member", "mut Ps* p = nullptr; unsafe { return p->b == 42; }", 18, 3)
compare("null-element-guard", "mut Box* p = nullptr; unsafe { return pass(p->v[1]) == 42; }", 19, 3)
compare("dead-one-past", "mut Ps[2] k = {Ps(), Ps()}; mut Ps* p = &k[0]; if (k[0].b == 42) { mut Ps[2] d = {Ps(), Ps()}; unsafe { p = &d[0]; } } mut int j = 2; unsafe { return p[j].b == 42; }", 120, 5)
compare("dead-past-address", "mut Ps[2] k = {Ps(), Ps()}; mut Ps* p = &k[0]; if (k[0].b == 42) { mut Ps[2] d = {Ps(), Ps()}; unsafe { p = &d[0]; } } mut int j = 3; unsafe { p = p + j; } return true;", 119, 5)
compare("negative-below", "mut Pt t{}; int j = t.m.s.a - 2; unsafe { Pm* p = &t.m; return p->e[j].b == 42; }", 369, 5)
# A reference bound to a part below the referent through a negative index:
# the evaluator fails while locating, before charging the referent's path.
compare("negative-borrow", "mut Pt t{}; int j = t.m.s.a - 2; unsafe { Pm* p = &t.m; Ps& r = p->e[j]; return r.b == 42; }", 369, 5)

# An operator called on a pointer's referent, or on a member of it: the
# receiver is borrowed through the pointer as a method's is.
original = original.replace("constexpr int* stale", "class Op { public: mut int v = 40; mut int[3] a = {1,2,3}; constexpr Op() {} constexpr mut int& operator[](int i) mut { return this.a[i]; } constexpr void operator+=(int k) mut { this.v = this.v + k; } constexpr int operator+(int k) { return this.v + k; } };\nclass Oh { public: mut int z = 1; mut Op o{}; constexpr Oh() {} };\nconstexpr int* stale")
compare("operator-index", "mut Op o{}; unsafe { mut Op* p=&o; (*p)[1] += 40; return (*p)[1]==42; }", 170)
compare("operator-add", "mut Op o{}; unsafe { Op* p=&o; return *p + 2==42; }", 105)
compare("operator-assign", "mut Op o{}; unsafe { mut Op* p=&o; *p += 2; } return o.v==42;", 114)
compare("operator-member", "mut Oh h{}; unsafe { mut Oh* p=&h; p->o[1] += 40; return p->o[1]==42; }", 222)
compare("operator-member-add", "mut Oh h{}; unsafe { mut Oh* p=&h; return p->o + 2==42; }", 136)
compare("operator-null", "unsafe { mut Op* p=nullptr; *p += 2; } return true;", 19, 3)

# The address of a part of a pointer's referent names the referent's root,
# with the generation the pointer designated: an element of an array in it
# is an element pointer, and forming it checks no lifetime (an access does).
compare("derive-field", "mut Pm m{}; unsafe { mut Pm* p=&m; int* q=&p->s.b; return *q==42; }", 152)
compare("derive-element", "mut Pm m{}; int k=m.s.a; unsafe { mut Pm* p=&m; Ps* q=&p->e[k]; return q->b==42 && q==&m.e[1] && q-&p->e[0]==1; }", 194)
compare("derive-heap", "mut std::unique_ptr<Pm> h=std::make_unique<Pm>(); unsafe { mut Pm* p=&(*h); int* q=&p->e[1].b; return *q==42; }", 205)
compare("derive-index", "mut Pm[2] a={Pm(), Pm()}; unsafe { mut Pm* p=&a[0]; int* q=&p[1].e[1].b; return *q==42; }", 247)
compare("derive-dead", "mut Pm t{}; mut Pm* p=&t; if (t.s.a==1) { mut Pm o{}; unsafe { p=&o; } } unsafe { int* q=&p->e[1].b; return q!=nullptr; }", 252)
compare("derive-dead-use", "mut Pm t{}; mut Pm* p=&t; if (t.s.a==1) { mut Pm o{}; unsafe { p=&o; } } unsafe { int* q=&p->e[1].b; return *q==42; }", 216, 3)
compare("derive-null-index", "unsafe { mut Pm* p=nullptr; int* q=&p[1].s.b; return q!=nullptr; }", 19, 3)

# An index guard on a part of p[j] reads that part: it forms no address of
# its own, and an index out of range fails where the evaluator's does.
compare("guard-in", "mut Pm[2] a={Pm(), Pm()}; int k=a[0].s.a; unsafe { mut Pm* p=&a[0]; return pass(p[1].e[k].b)==42; }", 284)
compare("guard-past", "mut Pm[2] a={Pm(), Pm()}; int k=a[0].s.a+2; unsafe { mut Pm* p=&a[0]; return pass(p[1].e[k].b)==42; }", 213, 5)
compare("guard-neg", "mut Pm m{}; int k=m.s.a-2; unsafe { mut Pm* p=&m; int j=k+1; return p[j].e[k].b==42; }", 124, 5)

# An operator whose receiver and argument are both members reached through
# pointers into array elements: each forms its own address once, charging
# its referent's path once.
original = original.replace("constexpr int* stale", "class Oe { public: mut int v = 7; constexpr Oe() {} constexpr bool operator==(Oe& o) { return this.v == o.v; } constexpr int operator-(Oe& o) { return this.v - o.v; } };\nclass Oa { public: mut Oe e{}; mut Oe[2] f = {Oe(), Oe()}; constexpr Oa() {} };\nconstexpr int* stale")
compare("operator-element-same", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[1]; return p->e == p->e; }", 209)
compare("operator-element-two", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[1]; mut Oa* q=&k[0]; return p->e == q->e; }", 216)
compare("operator-element-part", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[0]; return p->e - p->f[1] == 0; }", 227)
# One member operand through an element pointer: the call designates its
# receiver, so its access charges the element's path once (not at both or
# neither of the member's resolve and the receiver's address).
compare("operator-element-one", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[1]; return p->e == k[0].e; }", 213)
