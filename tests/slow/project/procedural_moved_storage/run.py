"""Compare both macro engines on destructor counts where storage is reused.

A moved-out object's cleanup is skipped. Native code recognises it by a record
of its address, so a record must never decide over the object that holds the
address next. Every case counts destructor runs (a Loud adds 1, a Shout of the
same size 100) and fails in the macro itself when the count is wrong.
"""
import atexit
import os
from pathlib import Path
import re
import subprocess
import sys

LOOP = "for (mut uint64_t i = 0; i < 4u64; i += 1) "
SHIFTS = "round<Plain>(p, true); shift1(p, 0); shift2(p, 0); shift3(p, 0); shift4(p, 0); "
# name, helper body, destructor count (None: the body fails after a move)
cases = [
    # Objects without a cleanup leave no record for the next one.
    ("plain", SHIFTS + "round<Loud>(p, false);", 16),
    ("live", "round<Loud>(p, false); round<Loud>(p, false);", 32),
    ("moved", "round<Loud>(p, true); round<Loud>(p, false);", 32),
    # Another type of the same size, loops, returns and reused frames.
    ("two_types", "one<Loud>(p, true, 0); one<Shout>(p, true, 0); one<Loud>(p, false, 0); one<Shout>(p, false, 0);", 808),
    ("loop", LOOP + "{ mut Pair<Loud> x = Pair<Loud>(p); if (i % 2u64 == 0u64) { Loud part = std::move(x).take_a(); } }", 8),
    ("returns", "for (mut uint64_t i = 0; i < 6u64; i += 1) { one<Loud>(p, i % 2u64 == 0u64, i % 3u64); one<Shout>(p, i % 2u64 == 1u64, i % 3u64); }", 1818),
    ("frames", LOOP + "{ deep<Loud>(p, true, i); deep<Shout>(p, false, i); deep<Loud>(p, false, 3u64 - i); }", 1632),
    # Whole objects, their replacement, and a second replacement.
    ("whole", LOOP + "{ mut Pair<Loud> x = Pair<Loud>(p); if (i % 2u64 == 0u64) { Pair<Loud> y = std::move(x).whole(); } } one<Loud>(p, false, 0);", 12),
    ("whole_loud", LOOP + "{ mut Loud x = Loud(p); if (i % 2u64 == 0u64) { Loud y = std::move(x).whole(); } } one<Loud>(p, false, 0);", 8),
    ("replaced", "mut Pair<Loud> x = Pair<Loud>(p); { Pair<Loud> y = std::move(x).whole(); } x = Pair<Loud>(p); { Loud z = std::move(x).take_a(); } x = Pair<Loud>(p); one<Loud>(p, false, 0);", 10),
    # A member of a larger object, an element, and storage off the stack.
    ("member", LOOP + "{ mut Box x = Box(p); if (i % 2u64 == 1u64) { Loud y = std::move(x).take(); } } one<Shout>(p, false, 0);", 404),
    ("elements", LOOP + "{ mut Loud[3] a = {Loud(p), Loud(p), Loud(p)}; { Loud y = std::move(a[1]); } } one<Shout>(p, false, 0);", 412),
    ("owned", LOOP + "{ mut std::unique_ptr<Pair<Loud>> h = std::make_unique<Pair<Loud>>(p); { Loud y = std::move(h->a); } } one<Shout>(p, false, 0);", 408),
    ("slots", "mut std::vector<Pair<Loud>> v = std::vector<Pair<Loud>>(); for (mut uint64_t i = 0; i < 9u64; i += 1) { v.push_back(Pair<Loud>(p)); } v.pop_back(); v.clear(); one<Shout>(p, true, 0);", 418),
    ("optional", LOOP + "{ mut std::optional<Loud> o = std::optional<Loud>(Loud(p)); if (i % 2u64 == 0u64) { Loud y = std::move(o).value(); } } one<Shout>(p, false, 0);", 404),
    # A payload: moved out whole, one part moved out of it, or replaced.
    ("payload", LOOP + "{ mut Cell c = Cell::both(Loud(p), Loud(p)); if (i % 2u64 == 0u64) { Cell d = std::move(c); } } one<Shout>(p, false, 0);", 408),
    ("payload_part", LOOP + "{ mut Cell c = Cell::held(Loud(p)); if (i % 2u64 == 0u64) { switch (std::move(c)) { case Cell::held(y): { if (y.b == 9u64) { return; } break; } default: { break; } } } } one<Shout>(p, false, 0);", 404),
    ("payload_owner", LOOP + "{ mut Cell c = Cell::owned(std::make_unique<Loud>(p)); if (i % 2u64 == 0u64) { switch (std::move(c)) { case Cell::owned(y): { if (y->b == 9u64) { return; } break; } default: { break; } } } } one<Shout>(p, false, 0);", 404),
    ("payload_half", LOOP + "{ mut Cell c = Cell::both(Loud(p), Loud(p)); switch (std::move(c)) { case Cell::both(y, z): { if (i % 2u64 == 0u64) { Loud w = std::move(y); } if (z.b == 9u64) { return; } break; } default: { break; } } } one<Shout>(p, false, 0);", 408),
    ("payload_replaced", "mut Cell c = Cell::held(Loud(p)); { Cell d = std::move(c); } c = Cell::both(Loud(p), Loud(p)); c = Cell::none; one<Shout>(p, false, 0);", 403),
    # A failure after a move, here and in a call that reuses the storage.
    ("fails", "mut Pair<Loud> x = Pair<Loud>(p); Loud y = std::move(x).take_a(); *p = divide(1, y.b - 2u64);", None),
    ("fails_deep", "mut Pair<Loud> x = Pair<Loud>(p); Loud y = std::move(x).take_a(); one<Loud>(p, true, 0); mut Pair<Loud> z = Pair<Loud>(p); *p = divide(1, z.b.b - 2u64);", None),
]
# Cases also compared inside the budget. The last steps are where a limit
# runs out between the last move and the cleanups it leaves behind.
swept = {"replaced", "member", "fails"}
EVERY = int(os.environ.get("EVERY", "0"))

# Without one of these the compiler saves into the user's own macro store.
if not (os.environ.get("GTI_MACRO_DISABLE_CACHE") == "1" or
        re.fullmatch("[0-9a-f]{64}",
                     os.environ.get("GTI_MACRO_CACHE_NAMESPACE", ""))):
    sys.exit("run.py: set GTI_MACRO_DISABLE_CACHE=1 or a private "
             "GTI_MACRO_CACHE_NAMESPACE of 64 lowercase hex digits")

# Each case writes library.gti from this template; the template is put back
# when the run ends, also on a failure, so a later run reads it again.
template = Path("library.gti").read_text()
atexit.register(Path("library.gti").write_text, template)
start, tail = template.split("constexpr void work(uint64_t* p) {", 1)
_, end = tail.split("\n}", 1)
row = re.compile(r"^macro-execution engine=\S+ (steps=(\d+) .*)$", re.M)


def run(name, engine, *flags):
    output = Path(f"{name}-{engine}").resolve()
    # The validation makes a record left at the end of a request an error.
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1",
               GTI_COMPILER_VALIDATION="1")
    result = subprocess.run(
        [sys.argv[1], "main.gti", *flags, "--emit-mir", "-o", str(output)],
        capture_output=True, text=True, env=env, timeout=120)
    log = result.stderr
    rows = row.findall(log)
    assert len(rows) == 1 or (flags and not rows), (name, engine, flags, log)
    return (result.returncode, rows[0][0] if rows else None,
            int(rows[0][1]) if rows else 0,
            [line for line in log.splitlines()
             if ": error[" in line or ": note:" in line])


def write(body, count, offsets):
    Path("library.gti").write_text(
        start + "constexpr void work(uint64_t* p) {\n  unsafe { " + body +
        " }\n}" + end.replace("OFFSETS", "true" if offsets else "false")
        .replace("WANTED", str(count * (6 if offsets else 1))))


for name, body, count in cases:
    if len(sys.argv) > 2 and name not in sys.argv[2:]:
        continue
    # A stale record matters only where a later object has exactly its address,
    # so one request runs the body in frames shifted by 0 to 5 words.
    write(body, count or 0, True)
    interpreter, native = run(name, "interpreter"), run(name, "aot")
    assert interpreter == native, (name, interpreter, native)
    assert (interpreter[0] == 0) == (count is not None), (name, interpreter)
    if name in swept:
        write(body, count or 0, False)
        interpreter = run(name, "interpreter")
        steps = interpreter[2]
        # A limit also pays for what precedes the macro, so the macro's last
        # steps are reached only by limits above its own cost.
        limits = (range(1, steps + 40, EVERY) if EVERY else
                  [*range(steps // 4, steps, steps // 6), *range(steps - 4, steps + 32, 5)])
        for limit in limits:
            flags = ("--constexpr-steps", str(limit))
            left, right = run(name, "interpreter", *flags), run(name, "aot", *flags)
            assert left == right, (name, limit, left, right)
