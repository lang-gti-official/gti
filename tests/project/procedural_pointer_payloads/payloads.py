"""Differential coverage for payload enums through a raw pointer in native
macros: a switch on a pointer's referent or a member of it, and an address
formed inside a variant, which selects that variant wherever it is used."""
import os
from pathlib import Path
import re
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "Shape s = Shape::pair({1, 2, 38}, 4); return pick(&s) == 42;"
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


compare("switch", body, 119)
compare("switch-element", "Shape[2] a = {Shape::none, Shape::pair({1, 2, 38}, 4)}; return pick(&a[1]) == 42;", 150)
compare("switch-element-limit", "Shape[2] a = {Shape::none, Shape::pair({1, 2, 38}, 4)}; return pick(&a[1]) == 42;", 97, 4, "--constexpr-steps", "117")
compare("switch-member", "mut Holder[2] h = {Holder(), Holder()}; h[1].s = Shape::pair({1, 2, 3}, 40); return held(&h[1]) == 42;", 318)
compare("variant-live", "mut Shape s = Shape::part(Part()); mut int* p = nullptr; switch (s) { case Shape::part(mut auto& r): { p = at(r.arr[2]); break; } default: { break; } } unsafe { return *p == 42; }", 158)
compare("variant-same", "mut Shape s = Shape::part(Part()); mut int* p = nullptr; switch (s) { case Shape::part(mut auto& r): { p = at(r.arr[2]); break; } default: { break; } } s = Shape::part(Part()); unsafe { *p = 40; *p += 2; } switch (s) { case Shape::part(auto& r): return r.arr[2] == 42; default: return false; }", 247)
compare("variant-other", "mut Shape s = Shape::part(Part()); mut int* p = nullptr; switch (s) { case Shape::part(mut auto& r): { p = at(r.arr[2]); break; } default: { break; } } s = Shape::pair({1, 2, 3}, 4); unsafe { return *p == 42; }", 138, 5)
compare("variant-none-write", "mut Shape s = Shape::part(Part()); mut int* p = nullptr; switch (s) { case Shape::part(mut auto& r): { p = at(r.arr[2]); break; } default: { break; } } s = Shape::none; unsafe { *p = 42; } return true;", 126, 5)
compare("variant-moved", "mut Shape s = Shape::part(Part()); mut int* p = nullptr; switch (s) { case Shape::part(mut auto& r): { p = at(r.arr[2]); break; } default: { break; } } Shape m = std::move(s); unsafe { return *p == 42; }", 122, 3)
compare("variant-element", "mut Shape[2] a = {Shape::part(Part()), Shape::part(Part())}; mut int* p = nullptr; mut int* q = nullptr; switch (a[0]) { case Shape::part(mut auto& r): { p = at(r.arr[0]); break; } default: { break; } } switch (a[1]) { case Shape::part(mut auto& r): { q = at(r.arr[2]); break; } default: { break; } } a[0] = Shape::none; unsafe { return *q == 42; }", 337)
compare("reference-other", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; switch (s) { case Shape::pair(auto& x, auto& y): { unsafe { *q = Shape::none; } return y == 42; } default: return false; }", 67, 5)
compare("reference-same", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; switch (s) { case Shape::pair(auto& x, auto& y): { unsafe { *q = Shape::pair({4, 5, 6}, 42); } return y == 42; } default: return false; }", 117)
compare("reference-write", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; switch (s) { case Shape::pair(_, mut auto& y): { unsafe { *q = Shape::none; } y = 5; return false; } default: return false; }", 61, 5)
compare("reference-call", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; switch (s) { case Shape::pair(auto& x, auto& y): { unsafe { *q = Shape::none; } return same(y); } default: return false; }", 67, 5)
compare("reference-pointer", "mut Shape s = Shape::part(Part()); mut int* p = nullptr; switch (s) { case Shape::part(mut auto& r): { p = at(r.arr[2]); break; } default: { break; } } unsafe { mut int& r = *p; s = Shape::pair({1, 2, 3}, 4); return r == 42; }", 154, 5)
compare("reference-field", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; switch (s) { case Shape::pair(auto& x, auto& y): { Ref f{y}; unsafe { *q = Shape::none; } return f.get(); } default: return false; }", 103, 5)
compare("reference-field-read", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; switch (s) { case Shape::pair(auto& x, auto& y): { Ref f{y}; unsafe { *q = Shape::none; } return f.r == 42; } default: return false; }", 99, 5)
compare("receiver", "mut Wrap w = Wrap::box(Box()); switch (w) { case Wrap::box(auto& b): return b.ok(); default: return false; }", 93)
compare("receiver-other", "mut Wrap w = Wrap::box(Box()); mut Wrap* q = &w; switch (w) { case Wrap::box(mut auto& b): return b.chg(q); default: return false; }", 69, 5)
compare("nested-switch", "mut Outer o = Outer::in(Shape::pair({1, 2, 3}, 42), 6); mut Outer* q = &o; switch (o) { case Outer::in(auto& i, auto& t): { unsafe { *q = Outer::none; } switch (i) { case Shape::pair(auto& x, auto& y): return y == 42; default: return false; } } default: return false; }", 78, 5)
compare("mutable-binding", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; switch (s) { case Shape::pair(_, mut auto& y): { unsafe { *q = Shape::none; } mut int& z = y; z = 5; return false; } default: return false; }", 59, 5)
compare("reference-element", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; mut int k = 1; switch (s) { case Shape::pair(auto& x, auto& y): { Ref[2] f = {Ref(x[0]), Ref(y)}; unsafe { *q = Shape::none; } return f[k].r == 42; } default: return false; }", 157, 5)
compare("reference-element-same", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut int k = 1; switch (s) { case Shape::pair(auto& x, auto& y): { Ref[2] f = {Ref(x[0]), Ref(y)}; return f[k].r == 42; } default: return false; }", 192)
compare("element-address", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; mut int k = 1; switch (s) { case Shape::pair(auto& x, auto& y): { unsafe { *q = Shape::none; const int* z = &x[0]; return z[k] == 2; } } default: return false; }", 80, 5)
compare("element-address-restored", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut Shape* q = &s; mut int k = 1; switch (s) { case Shape::pair(auto& x, auto& y): { unsafe { *q = Shape::none; const int* z = &x[0]; *q = Shape::pair({1, 2, 3}, 42); return z[k] == 2; } } default: return false; }", 101, 5)
compare("element-address-same", "mut Shape s = Shape::pair({1, 2, 3}, 42); mut int k = 1; switch (s) { case Shape::pair(auto& x, auto& y): { unsafe { const int* z = &x[0]; return z[k] == 2 && y == 42; } } default: return false; }", 118)
library.write_text(original)

# The address of a part of a pointer's referent, formed inside a variant:
# forming it checks no variant (the address carries the check to its use),
# and an element of an array in a variant the enum no longer holds is a
# plain address, charged down to the payload node. The enum is replaced by a
# plain assignment, after the borrow the pointer came from has ended.
derive = "mut int k = 1; mut Part* q = nullptr; mut Shape s = Shape::part(Part()); switch (s) { case Shape::part(mut auto& r): { q = pat(r); break; } default: { break; } } "
compare("derive-other", derive + "s = Shape::pair({1, 2, 3}, 4); unsafe { int* z = &q->arr[k]; return z != nullptr; }", 162)
compare("derive-other-use", derive + "s = Shape::pair({1, 2, 3}, 4); unsafe { int* z = &q->arr[k]; return *z == 7; }", 129, 5)
compare("derive-restored", derive + "s = Shape::pair({1, 2, 3}, 4); unsafe { int* z = &q->arr[k]; s = Shape::part(Part()); return *z == 7; }", 206)
compare("derive-same", derive + "s = Shape::part(Part()); unsafe { int* z = &q->arr[k]; return *z == 7; }", 189)

# A switch on an element named through p[i], or a part of one below the
# referent: its by-reference bindings locate the element as *p's do, and an
# index guard below the referent reads it, checking its lifetime.
compare("index-switch", "Shape[2] a = {Shape::none, Shape::pair({1, 2, 38}, 4)}; return pickAt(&a[0], 1) == 42;", 154)
compare("index-switch-member", "mut Holder[2] h = {Holder(), Holder()}; h[1].s = Shape::pair({1, 2, 3}, 40); return heldAt(&h[0], 1) == 42;", 323)
compare("index-switch-part", "Row[2] r = {Row(), Row()}; return rowAt(&r[0], 1, 1) == 42;", 309)
dead = "mut int k = 1; mut Row[2] r = {Row(), Row()}; mut Row* p = &r[0]; if (k == 1) { mut Row[2] t = {Row(), Row()}; unsafe { p = &t[0]; } } "
compare("index-switch-dead", dead + "return rowAt(p, 1, k) == 42;", 260, 3)
compare("index-read-dead", dead + "unsafe { return p[1].k == 1; }", 248, 3)
compare("derive-referent", derive + "s = Shape::pair({1, 2, 3}, 4); unsafe { Part* z = &*q; return z != nullptr; }", 156)
compare("derive-referent-use", derive + "s = Shape::pair({1, 2, 3}, 4); unsafe { Part* z = &*q; return z->k == 1; }", 125, 5)
# Forming the referent itself (&*p, &p[i]) through a pointer to an array
# element projects the array again from the root, as any element's address
# does: the variant above it is checked there, and a variant changed since
# leaves a plain address that pointer arithmetic cannot move.
reform = "mut Shape s = Shape::part(Part()); mut int* p = nullptr; switch (s) { case Shape::part(mut auto& r): { p = at(r.arr[0]); break; } default: { break; } } mut int* q = nullptr; "
compare("reform-live", reform + "unsafe { q = &p[2]; return *q == 42; }", 170)
compare("reform-other", reform + "unsafe { q = &*p; } s = Shape::none; unsafe { return *q == 42; }", 136, 5)
compare("reform-plain", reform + "s = Shape::none; unsafe { q = &*p; q = q + 2; } return true;", 134, 5)
# A plain address whose variant comes back is that element again once it
# is formed again: pointer arithmetic moves it within the array.
compare("reform-back", reform + "s = Shape::none; unsafe { q = &*p; } s = Shape::part(Part()); mut int* r = nullptr; unsafe { r = &*q; r = r + 2; return *r == 42; }", 228)
