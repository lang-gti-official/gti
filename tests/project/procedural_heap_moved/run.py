"""A member moved out of a unique owner's object (t->u), reached through a
pointer formed before the move: a read, a write or a compound write of it
fails there, and replacing it through the pointer charges its old value's
cleanup once and skips it. A member moved out of a local and replaced
through a pointer is restored the same way, and the local's cleanup then
destroys the replacement. A pointer to the moved member, a borrow of a part
of it, a member of a moved inner object, a member moved out through the
pointer itself (also into a local's member or a fixed array's element),
a member of a fixed array's element, a member moved twice, a text member
and a vector element's member, also with the element replaced whole, behave
the same way. After such a move a borrow of the whole object (by name,
through its owner, through a vector's element access, or a raw borrow)
fails, and a read through a reference parameter fails over the moved
member but not beside it. Both macro engines stop alike, also one budget before the end
and at it."""
import os
import re
import subprocess
import sys

row = re.compile(r"^macro-execution engine=\S+ (steps=(\d+) failure=(\d+) "
                 r"function=\d+ block=\d+ instruction=\d+)$", re.M)


def run(engine, main, steps=None):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    args = [sys.argv[1], main, "--emit-mir", "-o", os.devnull]
    if steps:
        args += ["--constexpr-steps", str(steps)]
    result = subprocess.run(args, capture_output=True, text=True, env=env,
                            timeout=60)
    assert result.returncode != 64, (engine, main, steps, result.stderr)
    rows = row.findall(result.stderr)
    assert len(rows) <= 1 and (rows or steps), (engine, main, result.stderr)
    notes = [re.sub(r"^\S*/", "", line) for line in result.stderr.splitlines()
             if ": error[" in line or ": note:" in line]
    return result.returncode, [r[0] for r in rows], notes, rows


total = 1000000


def requested(main):
    env = dict(os.environ, GTI_MACRO_ENGINE="interpreter",
               GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1")
    result = subprocess.run([sys.argv[1], main, "--emit-mir", "-o", os.devnull,
                             "--constexpr-steps", str(total)],
                            capture_output=True, text=True, env=env,
                            timeout=60)
    found = re.findall(r"^macro-request .* steps=(\d+)", result.stderr, re.M)
    assert len(found) == 1, (main, result.stderr)
    return int(found[0])


# (main, exit code, the macro's failure: 0 completes, 3 non-constant
# reference)
cases = [("read_child.gti", 65, 3), ("write_child.gti", 65, 3),
         ("add_child.gti", 65, 3), ("replaced.gti", 0, 0),
         ("local_replaced.gti", 0, 0), ("local_loop.gti", 0, 0),
         ("member_pointer.gti", 65, 3), ("borrowed_part.gti", 65, 3),
         ("inner_whole.gti", 65, 3), ("pointer_move.gti", 0, 0),
         ("pointer_move_local.gti", 0, 0), ("text_member.gti", 65, 3),
         ("element_member.gti", 65, 3), ("field_pointer_move.gti", 0, 0),
         ("array_pointer_move.gti", 0, 0), ("array_member.gti", 65, 3),
         ("heap_twice.gti", 65, 3), ("element_replaced.gti", 0, 0),
         ("borrow_local.gti", 65, 3), ("borrow_owned.gti", 65, 3),
         ("borrow_element.gti", 65, 3), ("raw_borrow_element.gti", 65, 3),
         ("param_local.gti", 65, 3), ("param_element.gti", 65, 3),
         ("param_sibling.gti", 0, 0)]
for main, code, failure in cases:
    interpreter, native = run("interpreter", main), run("aot", main)
    assert interpreter[:3] == native[:3], (main, interpreter, native)
    assert interpreter[0] == code, (main, interpreter)
    assert int(interpreter[3][0][2]) == failure, (main, interpreter)
    # The total budget includes staging before the macro runs: the request
    # reports the steps left for the macro under a known total.
    steps = int(interpreter[3][0][1])
    staged = total - requested(main)
    for limit in (staged + steps - 1, staged + steps):
        a = run("interpreter", main, limit)
        b = run("aot", main, limit)
        assert a[:3] == b[:3], (main, limit, a, b)
