"""Compare both macro engines on moved receiver fields, pointers into
destroyed owned objects and owner allocations refused when reached.

The engines are compared with each other in one compiler, never with saved
step counts, so a change to the interpreter's charges moves both together.
"""
import os
from pathlib import Path
import re
import subprocess
import sys

H = ("mut int k = 1; mut int* p = adr(k); mut std::unique_ptr<I> h = "
     "std::make_unique<I>(); p = adr(h->b); ")
SCOPE = ("mut int k = 1; mut int* p = adr(k); { mut std::unique_ptr<I> h = "
         "std::make_unique<I>(); p = adr(h->b); } ")
# name, helper body, whether the macro completes, limits to sweep
cases = [
    # Pointers into a destroyed owned object compare by allocation.
    ("scope_cmp", SCOPE + "mut int* q = adr(k); if (q == p) { return 1; } return 2;", True),
    ("reset_cmp", H + "h = std::make_unique<I>(); mut int* q = adr(h->b); if (q == p) { return 1; } return 2;", True),
    ("reset_null", H + "h = nullptr; mut int k2 = 1; mut int* q = adr(k2); if (q == p) { return 1; } return 2;", True),
    ("two_dead", H + "h = std::make_unique<I>(); mut int* q = adr(h->b); h = nullptr; if (q == p) { return 1; } return 2;", True),
    # A field moved out through the receiver is skipped by its next cleanup.
    ("up_reset", "mut std::unique_ptr<int> p = std::make_unique<int>(5); p.reset(); if (p == nullptr) { return 1; } return 2;", True),
    ("up_null_twice", "mut std::unique_ptr<int> p = std::make_unique<int>(5); p = nullptr; p = nullptr; if (p == nullptr) { return 1; } return 2;", True),
    ("up_reset_rec", "mut std::unique_ptr<I> p = std::make_unique<I>(); p = nullptr; if (p == nullptr) { return 1; } return 2;", True),
    ("opt_rval_s", "mut std::optional<S> x = std::optional<S>(S()); S y = std::move(x).value(); return y.b;", True),
    # The record of a moved field must not outlive its object: the same
    # storage is reused by later scopes, iterations, calls and parameters.
    ("loop_cond", "mut int t = 0; mut int i = 0; while (i < 4) { mut Q q = Q(); if (i % 2 == 0) { t = t + std::move(q).take(); } else { t = t + q.b; } i = i + 1; } return t;", True),
    ("frames", "return f(true) + f(false) + f(true) + f(false);", True),
    ("param", "mut int t = g(Q()); { mut Q z = Q(); t = t + z.b; } return t + g(Q());", True),
    ("vec_grow", "mut int t = 0; mut std::vector<Q> v{}; mut int i = 0; while (i < 3) { t = t + f(i % 2 == 0); v.push_back(Q()); i = i + 1; } return t + int(v.size());", True),
    # An owner allocation the evaluator refuses is refused only when reached.
    ("dormant_obj", "if (id(1) > 5) { mut std::unique_ptr<I> p = std::make_unique<I>(I(3)); return p->a; } return 6;", True),
    ("dormant_loop", "mut int t = 0; mut int i = 0; while (i < 3) { if (id(i) > 10) { mut std::unique_ptr<I> p = std::make_unique<I>(I(i)); t = t + p->a; } i = i + 1; } return t;", True),
    ("live_obj", "if (id(9) > 5) { mut std::unique_ptr<I> p = std::make_unique<I>(I(3)); return p->a; } return 6;", False),
]
# Cases also compared inside the budget, at these fractions of their work.
swept = {"opt_rval_s", "loop_cond"}

source = Path("library.gti").read_text()
start, tail = source.split("constexpr int helper() {", 1)
_, end = tail.split("\n}", 1)
row = re.compile(r"^macro-execution engine=\S+ (steps=(\d+) .*)$", re.M)


def run(name, engine, *flags):
    output = Path(f"{name}-{engine}").resolve()
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1")
    result = subprocess.run([sys.argv[1], "main.gti", *flags, "-o", str(output)],
                            capture_output=True, text=True, env=env, timeout=60)
    log = result.stderr
    rows = row.findall(log)
    assert len(rows) == 1 or (flags and not rows), (name, engine, flags, log)
    return (result.returncode, rows[0][0] if rows else None,
            int(rows[0][1]) if rows else 0,
            [line for line in log.splitlines()
             if ": error[" in line or ": note:" in line])


for name, body, completes in cases:
    Path("library.gti").write_text(
        start + "constexpr int helper() {\n  " + body + "\n}" + end)
    interpreter, native = run(name, "interpreter"), run(name, "aot")
    assert interpreter == native, (name, interpreter, native)
    assert (interpreter[0] == 0) == completes, (name, interpreter)
    if name in swept:
        steps = interpreter[2]
        for limit in sorted({steps // 2, steps - 1}):
            flags = ("--constexpr-steps", str(limit))
            assert run(name, "interpreter", *flags) == run(name, "aot", *flags), (name, limit)
