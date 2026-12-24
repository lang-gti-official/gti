"""What a compiler prints when its native engine does not give a macro's
result, in both wordings the final run meets (RFC 0020 Phase 7).

Phase 7 (in the tied commit d25bf8862), src/compiler/semantic_diagnostics.cpp
proceduralFailureText:
    error[GTI-S2124]: The native macro engine does not support procedural macro 'M': X
    error[GTI-S2124]: The native macro engine could not run procedural macro 'M': X

Three classes, kept apart (coordinator, P7-TOOLS):
  "unsupported"  does not support: X is the worker's reason ("procedural
                 host: ..." for a refused form) or L-1, one value of 8 MiB or
                 more (limit "L-1"). Any reason is this class.
  "limit"        could not run, X one of the native limits L-2 to L-5
                 (phase7/known-holes.md). procedural_protocol.cpp
                 requireServedHost strips the protocol's "native limit: "
                 prefix, so the printed X is the limit's own text.
  "host"         could not run, X a host failure: one of HOST_FAILURES, the
                 texts the driver gives ProceduralHostUnavailable or an invalid
                 host response, the system's refusal of memory among them.
A "could not run" whose X is none of these is no class: parse() raises
Unknown, so a tool fails rather than count it as something else.

Before Phase 7 (every phase 6 prefix, main's 7b4e597f1 and the VM's HL
f9140eb53), one wording for all of them, class "old":
    error[GTI-S2124]: This constexpr call requires the verified MIR execution
    profile. Forced AOT macro execution failed: procedural host: X
On the product under test that wording is an error: product_failure() and
parse(..., product=True) raise Unknown for it. The interpreter's own "This
constexpr call requires the verified MIR execution profile. This operation is
outside ..." is not a native failure and matches nothing here.
"""
from __future__ import annotations

import functools
import re
from pathlib import Path
from typing import NamedTuple

UNSUPPORTED = "The native macro engine does not support procedural macro '"
COULD_NOT_RUN = "The native macro engine could not run procedural macro '"
INVALID = "invalid procedural host response"
HOST = "procedural host: "
OLD = "Forced AOT macro execution failed: "

N = r"\d+"
# The limits' texts, as the tied commit's sources build them (known-holes.md L-1 to L-5).
LIMITS = {
    "L-1": re.compile(rf".* uses a value of {N} bytes; the native engine allows less than {N}"),
    "L-2": re.compile(rf"its nested calls need {N} bytes of stack; the native engine allows at most {N}"),
    "L-3": re.compile(rf"its live objects and pointers need {N} bytes; the native engine allows at most {N}"),
    "L-4": re.compile(rf"its calls of std\.syntax, std\.macro and text services number {N}; "
                      rf"the native engine allows at most {N}"),
    "L-5": re.compile(rf"its calls of std\.syntax, std\.macro and text services take this many bytes to send: {N}; "
                      rf"the native engine allows at most {N}"),
}
# The texts a host failure starts with: src/driver/procedural_worker.cpp,
# procedural_library.cpp and procedural_protocol.cpp (ProceduralHostUnavailable,
# invalidHostResponse, the memory the system refused).
HOST_FAILURES = (
    INVALID, "the system refused ", "procedural worker timed out", "lost procedural worker",
    "procedural worker killed by ", "the running compiler's executable ", "cannot start procedural worker: ",
    "cannot stage a native macro image", "cannot create a directory in ", "unsupported procedural host",
    "there is no temporary directory", "cannot write to the temporary directory ", "no linker",
    "procedural link timed out: ", "procedural link failed: ",
)

_NEW = re.compile(r"The native macro engine (does not support|could not run) procedural macro '([^']*)': (.*)")
# Before Phase 7 every tool keyed a refusal on "procedural host:" alone (18,259
# past refusals, lifetimes.py); the old wording is either form.
_OLD = re.compile(re.escape(OLD) + r"(.*)|(procedural host: .*)")
# A pattern for re.search over printed text: any native failure, either wording.
ANY = re.compile(r"The native macro engine (?:does not support|could not run) procedural macro '|"
                 + re.escape(OLD) + "|procedural host: ")


class Unknown(Exception):
    """A native failure in no class, or the old wording from the product."""


class Failure(NamedTuple):
    kind: str            # unsupported, limit, host or old
    macro: str | None    # None for the old wording
    detail: str
    limit: str | None    # L-1 to L-5, else None


def _limit(detail: str, *names: str) -> str | None:
    return next((n for n in names if LIMITS[n].fullmatch(detail.strip())), None)


def parse(line: str, product: bool = False) -> Failure | None:
    """The native failure a printed line reports, else None. Raises Unknown
    for a "could not run" in no class, and, with product=True (the compiler
    under test, not MAIN or HL), for the wording before Phase 7."""
    m = _NEW.search(line)
    if m:
        detail = m[3]
        if m[1] == "does not support":
            return Failure("unsupported", m[2], detail, _limit(detail, "L-1"))
        found = _limit(detail, "L-2", "L-3", "L-4", "L-5")
        if found:
            return Failure("limit", m[2], detail, found)
        if detail.startswith(HOST_FAILURES):
            return Failure("host", m[2], detail, None)
        raise Unknown(f"a native failure in no class (not L-2 to L-5, not a host failure): {line.strip()[:300]}")
    m = _OLD.search(line)
    if m:
        if product:
            raise Unknown(f"the product under test printed the wording before Phase 7: {line.strip()[:300]}")
        return Failure("old", None, m[1] if m[1] is not None else m[2], None)
    return None


@functools.lru_cache(maxsize=None)
def phase7(gti: str | Path) -> bool:
    """Whether a compiler has the Phase 7 wording (its binary holds the text
    "The native macro engine "). Such a compiler is judged as the product:
    the wording before Phase 7 from it is an error. MAIN 7b4e597f1 and HL
    f9140eb53 do not hold it (checked: 7b4e597f1 0, d25bf8862 1)."""
    return b"The native macro engine " in Path(gti).resolve().read_bytes()


def product_failure(line: str) -> Failure | None:
    """parse() for the compiler under test."""
    return parse(line, product=True)


def is_native_failure(line: str, product: bool = False) -> bool:
    return parse(line, product) is not None


def reason(line: str, product: bool = False) -> str | None:
    """The reason alone, as the refusal tables keyed it before: the text
    after "procedural host: " where there is one, else the whole detail."""
    p = parse(line, product)
    if p is None:
        return None
    detail = p.detail
    return detail.split(HOST, 1)[1].strip() if HOST in detail else detail.strip()
