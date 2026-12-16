"""Step-budget boundaries for native procedural lifetime parity. For every
case, the budget one below its charge and exactly its charge must give the same first failure and charge under both engines (the full
budget answers are recorded in tests/project/procedural_lifetime_parity)."""
CASES = {
    'rec_field_ptr_after_take': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut Tw s{}; s.y = 42; unsafe { mut int* p = &s.y; auto n = std::take_at(&s); return *p; }"], (46, 3, 2, 1, 16)),
    'rec_first_field_then_take': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 42; unsafe { mut int* p = &s.x; auto m = *p; auto n = std::take_at(&s); return n.x; }"], (79, 0, 0, 0, 0)),
    'rec_whole_then_field': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 42; unsafe { mut On* q = &s; mut int* p = &s.x; return q->x + *p - 42; }"], (76, 0, 0, 0, 0)),
    'rec_first_field_after_destroy': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 42; unsafe { mut int* p = &s.x; std::destroy_at(&s); return *p; }"], (37, 3, 2, 1, 15)),
    'rec_first_field_write_after_take': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; ", "mut On s{}; s.x = 1; unsafe { mut int* p = &s.x; auto n = std::take_at(&s); *p = 42; return 42; }"], (39, 3, 2, 1, 17)),
    'rec_move_field': (["import std.vector; export class Mv { public: mut std::vector<int> a{}; mut int b = 2; constexpr Mv() {} }; ", "mut Mv s{}; auto t = std::move(s.a); return 42;"], (592, 0, 0, 0, 0)),
    'rec_nested_first': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} }; ", "mut Ou s{}; s.a.x = 40; unsafe { mut On* p = &s.a; auto n = p->x; return n + s.b; }"], (94, 0, 0, 0, 0)),
    'rec_nested_take_inner': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} }; ", "mut Ou s{}; unsafe { auto n = std::take_at(&s.a); return n.x + 42; }"], (39, 2, 3, 1, 2)),
    'rec_destroy_field_only': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; unsafe { std::destroy_at(&s.y); } return 42;"], (65, 0, 0, 0, 0)),
    'rec_destroy_field_then_read': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; unsafe { std::destroy_at(&s.y); } return s.x + 42;"], (33, 3, 2, 1, 8)),
    'rec_destroy_field_construct_field': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; unsafe { std::destroy_at(&s.y); std::construct_at(&s.y, 42); } return s.y;"], (48, 3, 4, 1, 5)),
    'rec_ptr_member_after_destroy': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Tw s{}; s.y = 42; unsafe { mut Tw* q = &s; std::destroy_at(&s); return q->y; }"], (45, 3, 2, 1, 15)),
    'rec_nested_ptr_take_outer': (["export class On { public: mut int x = 0; constexpr On() {} }; export class Tw { public: mut int x = 0; mut int y = 0; constexpr Tw() {} }; export class Ou { public: mut On a{}; mut int b = 2; constexpr Ou() {} };", "mut Ou s{}; unsafe { mut On* p = &s.a; auto n = std::take_at(&s); return p->x + n.b; }"], (51, 3, 2, 2, 13)),
    'rec_empty_destroy_twice': (["export class Em { public: constexpr Em() {} };", "mut Em a{}; unsafe { std::destroy_at(&a); std::destroy_at(&a); } return 42;"], (24, 3, 3, 1, 2)),
    'elem_destroy_only': ("mut int[3] a={1,2,3}; unsafe { std::destroy_at(&a[1]); } return 42;", (57, 0, 0, 0, 0)),
    'elem_destroy_construct': ("mut int[3] a={1,2,3}; unsafe { std::destroy_at(&a[1]); std::construct_at(&a[1], 5); } return 42;", (43, 3, 4, 1, 5)),
    'rec_empty_recon': (["export class Em { public: constexpr Em() {} constexpr int v() { return 21; } }; ", "mut Em a{}; unsafe { std::destroy_at(&a); std::construct_at(&a); } return a.v() + 21;"], (75, 0, 0, 0, 0)),
    'rec_ctor_recon_stale_ptr': (["export class Pq { public: mut int x; mut int y; constexpr Pq(int a, int b) : x(a), y(b) {} }; ", "mut Pq s{1,2}; unsafe { auto p = &s; std::destroy_at(p); std::construct_at(p, 40, 2); return p->x + p->y; }"], (79, 3, 4, 1, 7)),
    'rec_ctor_recon_live': (["export class Pq { public: mut int x; mut int y; constexpr Pq(int a, int b) : x(a), y(b) {} }; ", "mut Pq s{1,2}; unsafe { std::destroy_at(&s); std::construct_at(&s, 40, 2); std::construct_at(&s, 1, 1); } return s.x + s.y;"], (106, 5, 4, 1, 7)),
}

import os
from pathlib import Path
import re
import subprocess
import sys

gti = sys.argv[1]
template = Path("library.gti").read_text()
marker = "constexpr int helper() {\n  return 42;\n}"
assert template.count(marker) == 1 and template.count("// prelude\n") == 1
TRACE = (r" steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)")


def run(engine, limit):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
               GTI_TRACE_MACRO_UNITS="1")
    done = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull,
                           "--constexpr-steps", str(limit)],
                          env=env, capture_output=True, text=True, timeout=60)
    log = done.stderr
    trace = re.findall(r"macro-execution engine=" + engine + TRACE, log)
    assert len(trace) == 1, (engine, limit, log)
    trace = tuple(map(int, trace[0]))
    request = re.findall(r"macro-request request=(\d+) producer=([0-9a-f]+) .* steps=(\d+)", log)
    outcome = re.findall(r"macro-outcome request=(\d+) producer=([0-9a-f]+) steps=(\d+) failure=(\d+) sealed=(\d+)", log)
    assert len(request) == len(outcome) == 1 and request[0][:2] == outcome[0][:2], (engine, log)
    assert outcome[0][2:] == (str(trace[0]), str(trace[1]), str(int(trace[1] == 0))), (engine, log)
    assert done.returncode == (65 if trace[1] else 0), (engine, limit, log)
    assert "macro-replay " not in log and "macro-orc " not in log, (engine, log)
    if engine == "aot":
        assert len(re.findall(r"macro-native request=" + request[0][0], log)) == 1, log
        assert "macro-run " not in log, log
    else:
        assert "macro-native " not in log, log
    diagnostics = [row for row in log.splitlines() if ": error[" in row or ": note:" in row]
    return trace, int(request[0][2]), diagnostics


def select(name):
    source = CASES[name][0]
    prelude, body = source if isinstance(source, list) else ("", source)
    Path("library.gti").write_text(template.replace("// prelude\n", prelude + "\n").replace(
        marker, "constexpr int helper() {\n  " + body + "\n}"))


def parity(name, limit):
    """Both engines give the same answer, first failure, charge and diagnostics."""
    interpreter = run("interpreter", limit)
    native = run("aot", limit)
    assert interpreter[0] == native[0] and interpreter[2] == native[2], (name, limit, interpreter, native)
    return interpreter


# The standard library's own constant initializers consume part of
# --constexpr-steps before the macro runs; measure that once.
select(next(iter(CASES)))
LARGE = 1000000
offset = LARGE - run("interpreter", LARGE)[1]
assert 0 < offset < 1000, offset

for name, (_, expected) in CASES.items():
    select(name)
    for budget in (expected[0] - 1, expected[0]):
        trace = parity(name, offset + budget)[0]
        # A failure detected on its last charged step needs exactly that
        # budget; anything less stops at the budget instead.
        if expected[1]:
            assert trace == expected if budget == expected[0] else trace[1] == 4, (name, budget, trace)
