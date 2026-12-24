"""One compile, and once more alone when the native host could not run a
request (A's 864d3ad0e prints macro-host-unavailable for a worker deadline,
a spawn failure, a lost or externally killed worker, a host link failure).

The 30 s worker deadline cannot tell a stalled machine from a native image
that never finishes, and a system memory kill looks the same (verifier
V44, coordinator ruling). So such a point is compiled again once with no
other compile of this process running (jobs 1):
- host-unavailable again: the class is "native-did-not-finish", a fault;
- otherwise it stays "host-unavailable", not run.
Both block; the final gate needs 0 of each. The first run is the one the
tools compare, so a point never passes on its rerun."""
from __future__ import annotations

import contextlib
import re
import subprocess
import threading

HOST = re.compile(r"^macro-host-unavailable ", re.M)

_cv = threading.Condition()
_active = 0      # compiles running under shared()
_alone = False   # a rerun holds the process
_want = 0        # reruns waiting for it

# Points (one compile each) with a host-unavailable record, and those of
# them that were host-unavailable again alone. list.append is atomic.
FIRST: list[str] = []
AGAIN: list[str] = []


@contextlib.contextmanager
def shared():
    global _active
    with _cv:
        while _alone or _want:
            _cv.wait()
        _active += 1
    try:
        yield
    finally:
        with _cv:
            _active -= 1
            _cv.notify_all()


@contextlib.contextmanager
def alone():
    global _alone, _want
    with _cv:
        _want += 1
        while _alone or _active:
            _cv.wait()
        _want -= 1
        _alone = True
    try:
        yield
    finally:
        with _cv:
            _alone = False
            _cv.notify_all()


def host_records(text: str | None) -> int:
    return len(HOST.findall(text or ""))


def rerun_alone(fn, label: str):
    """FN() once alone; whether its result's text still holds a
    host-unavailable record (a timeout counts as not finishing). FN
    returns that text."""
    with alone():
        try:
            text = fn()
        except subprocess.TimeoutExpired:
            text = None
    again = text is None or host_records(text) > 0
    FIRST.append(label)
    if again:
        AGAIN.append(label)
    return again


def run(args, *, label: str = "", **kw):
    """subprocess.run(ARGS, capture_output=True, text=True, **KW) under the
    shared gate; if its stderr holds a host-unavailable record, the same
    command once more alone. Returns (the first run, again): again is None
    when the first run had no such record."""
    kw.setdefault("capture_output", True)
    kw.setdefault("text", True)
    with shared():
        p = subprocess.run(args, **kw)
    if not host_records(p.stderr):
        return p, None
    again = rerun_alone(lambda: subprocess.run(args, **kw).stderr, label or " ".join(map(str, args)))
    return p, again


def counts() -> str:
    return (f"host-unavailable runs: {len(FIRST)}; native did not finish "
            f"(host unavailable again when rerun alone): {len(AGAIN)}")
