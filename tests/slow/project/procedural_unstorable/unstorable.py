"""Constant execution cannot hold a value of a payload enum that carries a
reference, or of anything containing one. Both macro engines stop with the
same unsupported-type failure where such a value would first be made, and
complete a unit in which it is never made. Types that hold no reference,
or hold one directly in a record, run in both."""
import os
from pathlib import Path
import re
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "mut int a = 3; Cell c = Cell(a); return c.r == 3;"
record = os.environ.get("RECORD")


def compare(tag, code, steps, failure=0, detail=""):
    assert body in original
    library.write_text(original.replace(body, code))
    diagnostics = []
    for engine in ("interpreter", "aot"):
        path = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", "-o", path],
                             capture_output=True, text=True, env=env, timeout=60)
        log = run.stderr
        if record:
            print(tag, engine, run.returncode, re.findall(r"steps=\d+ failure=\d+", log)[:1],
                  [s for s in log.splitlines() if "error[" in s][:1], flush=True)
            continue
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not path.exists() and "Evaluation stopped here." in log, log
            assert detail in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert record or diagnostics[0] == diagnostics[1], diagnostics


try:
    # Held for a moment: a record with a reference field, payload enums
    # without one, a record holding one, and an array of them.
    compare("cell", body, 62)
    compare("plain", "Plain p = Plain::pair(1, 2); switch (p) { case Plain::pair(auto& x, auto& y): return x + y == 3; default: return false; }", 76)
    compare("plain-box", "PlainBox b{}; switch (b.p) { case Plain::pair(auto& x, auto& y): return y == 2; default: return false; }", 115)
    compare("plain-array", "Plain[2] q = {Plain::none, Plain::pair(3, 4)}; switch (q[1]) { case Plain::pair(auto& x, auto& y): return x == 3; default: return false; }", 108)
    # Never held: the enum carrying the record, made directly, passed to a
    # call or returned from one, or made late in a loop.
    compare("held", "mut int a = 3; Held h = Held::cell(Cell(a), 2); return true;", 24, 2)
    compare("held-none", "Held h = Held::none; return true;", 3, 2)
    compare("argument", "return take(Held::pair(1, 2)) == 1;", 5, 2)
    compare("result", "mut int a = 3; Held h = make(a); return true;", 7, 2)
    compare("loop", "mut int a = 3; mut int r = 0; for (mut int i = 0; i < 4; i += 1) { r += i; if (i == 2) { Held h = Held::pair(r, i); } } return r == 6;", 81, 2)
    # A body that would clean up a record holding it, or borrow it, is
    # refused as it is entered, before anything in it runs.
    compare("box", "Box b = Box(); return true;", 2, 2, "cleanup type")
    compare("loan", "mut int r = 0; for (mut int i = 0; i < 4; i += 1) { r += i; } if (r == 6) { Held h = Held::none; Held& s = h; } return true;", 2, 2, "checked loans")
    # Named, and made only on a path that is not taken.
    compare("unreached", "mut int a = 3; if (a == 4) { Held h = Held::cell(Cell(a), 2); return take(make(a)) == 1; } return a == 3;", 44)
    # A pointer to a type it cannot hold is only ever null: what is reached
    # through one fails there, and a container of such a type that never
    # holds an element runs.
    compare("null-read", "unsafe { Node* q = nullptr; return q->v == 1; }", 8, 3)
    compare("null-write", "unsafe { mut Node* q = nullptr; q->v = 3; return true; }", 9, 3)
    compare("null-switch", "unsafe { Held* q = nullptr; switch (*q) { case Held::pair(auto& x, auto& y): return x == 1; default: return false; } }", 8, 2)
    compare("null-unreached", "mut int a = 3; unsafe { Node* q = nullptr; if (a == 4) { return q->v == 1; } } return a == 3;", 46)
    compare("empty-vector", "mut std::vector<Held> e{}; return e.size() == 0u64;", 608)
    # Storage for such a type is typed and resized like any other, but no
    # element of it is ever made: making one fails there.
    compare("reserve", "mut std::vector<Held> e{}; e.reserve(4u64); return e.capacity() == 4u64;", 2629)
    compare("reserve-node", "mut std::vector<Node> e{}; e.reserve(4u64); return e.capacity() == 4u64;", 2685)
    compare("regrow", "mut std::vector<Node> e{}; e.reserve(2u64); e.reserve(8u64); return e.capacity() == 8u64;", 4759)
    compare("emplace", "mut std::vector<Node> e{}; e.emplace_back(); return true;", 187, 2)
    # An array built from values converts each as a constant: a request-local
    # pointer is none, and only a nullptr_t value fits a read-only pointer.
    compare("pointer-array", "unsafe { int*[2] t = {nullptr, nullptr}; } return true;", 7, 2)
    compare("const-null-array", "unsafe { const int*[2] t = {nullptr, nullptr}; return t[1] == nullptr; }", 46)
    compare("const-pointer-array", "mut int a = 3; unsafe { const int*[2] t = {&a, nullptr}; } return true;", 11, 2)
    compare("pointer-array-member", "Nodes h = Nodes(); return h.n == 4;", 8, 2)
finally:
    library.write_text(original)
