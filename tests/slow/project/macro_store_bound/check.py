"""Compare builds whose saved records are evicted at every publication with
builds that save nothing: a missing record is made again, never missed.

usage: check.py GTI on|off   (resident libraries)"""
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
names = {kind: secrets.token_hex(32) for kind in ("free", "bound")}
roots = {kind: [home / f".gti-macro-{store}-v1" / name for store in ("producers", "libraries", "expansions")]
         for kind, name in names.items()}
assert not any(root.exists() for kind in roots.values() for root in kind)
main, library = Path("main.gti"), Path("library.gti")
sources = main.read_text(), library.read_text()


def compile(kind="free", **settings):
    output = Path("result").resolve()
    output.unlink(missing_ok=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_MACRO")}
    env.update(GTI_MACRO_ENGINE="aot", GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_CACHE_NAMESPACE=names[kind],
               # A build that enforces the lifetime check saves no proof.
               **{"GTI_NATIVE_BORROW_CHECK": "0", **settings})
    result = subprocess.run([sys.argv[1], "main.gti", "-o", output, "--progress=never"], capture_output=True, text=True, timeout=120, env=env)
    return result, output


def outcome(kind="free", **settings):
    """Status, messages, each macro's steps, and what the program returns."""
    result, output = compile(kind, **settings)
    log = result.stderr
    assert result.returncode in (0, 65), log
    messages = [re.sub(r"\(\d+\.\d+s\)$", "", line) for line in log.splitlines() if not re.match(r"macro-|project-replay", line)]
    steps = re.findall(r"^macro-execution engine=aot (.*)$", log, re.M)
    assert steps, log
    value = subprocess.run([output], timeout=5).returncode if result.returncode == 0 else None
    return (result.returncode, messages, steps, value), log


def records(kind):
    return [path for root in roots[kind] if root.exists() for path in root.iterdir()
            if not path.name.startswith(".")]


def size(path):
    return (path.stat().st_size + 4095) // 4096 * 4096


def edits():
    """An editing session: every step changes a macro, its input or a file."""
    main.write_text(sources[0])
    library.write_text(sources[1])
    for path in ("selection.txt", "a.txt"):
        Path(path).unlink(missing_ok=True)
    yield "first"
    yield "again"
    Path("selection.txt").write_text("a.txt")
    yield "failure"
    Path("a.txt").write_text("red")
    yield "file"
    for number in range(4, 6):
        library.write_text(sources[1].replace('literal("2"', f'literal("{number}"'))
        yield f"macro {number}"
    main.write_text("\n\n" + sources[0].replace("int local", "int other"))
    yield "undefined"
    main.write_text(sources[0].replace("local = 4", "local = 9"))
    yield "caller"


try:
    expected = [outcome(GTI_MACRO_DISABLE_CACHE="1")[0] for _ in edits()]
    assert not records("free")
    assert {status for status, *_ in expected} == {0, 65}, expected
    assert len({value for *_, value in expected}) >= 5, expected
    # An enforcing build says and makes the same, and leaves no proof.
    assert [outcome(GTI_NATIVE_BORROW_CHECK="1")[0] for _ in edits()] == expected
    assert not any(path.parent == roots["free"][0] for path in records("free")), records("free")
    for root in roots["free"]:
        shutil.rmtree(root, ignore_errors=True)
    assert [outcome()[0] for _ in edits()] == expected
    # Room for the largest record alone: each publication evicts the last.
    limit = max(map(size, records("free")))
    for resident in sys.argv[2:]:
        published = evicted = 0
        for step, wanted in zip(edits(), expected):
            found, log = outcome("bound", GTI_MACRO_RESIDENT=resident, GTI_MACRO_CACHE_BYTES=str(limit))
            assert found == wanted, (step, wanted, found, log)
            kept = records("bound")
            assert sum(map(size, kept)) <= limit, (step, kept)
            published += len(re.findall(r"^macro-library .* published=1", log, re.M))
            evicted += len(re.findall(r"^macro-store evicted=\d+ records=\d+ bytes=\d+ limit=%d$" % limit, log, re.M))
        assert published >= 5 and evicted >= published, (published, evicted)
        for root in roots["bound"]:
            shutil.rmtree(root, ignore_errors=True)
    for root in roots["free"]:
        shutil.rmtree(root)

    # A result stays usable when the proof and the library it came from are gone.
    list(edits())
    wanted, log = outcome()
    for root in roots["free"][:2]:
        shutil.rmtree(root)
    found, log = outcome()
    assert found == wanted and log.count("macro-replay ") == 3 and "macro-worker " not in log, log

    # 0 is no bound, less than a record is a store that stays empty.
    found, log = outcome("bound", GTI_MACRO_CACHE_BYTES="0")
    assert found == wanted and records("bound") and "macro-store " not in log, log
    for root in roots["bound"]:
        shutil.rmtree(root)
    found, log = outcome("bound", GTI_MACRO_CACHE_BYTES="1")
    assert found == wanted and not records("bound"), log
    for bad in ("", "-1", "2G", " 1", "1.5", "18446744073709551616"):
        result, output = compile("bound", GTI_MACRO_CACHE_BYTES=bad)
        assert result.returncode == 1 and not output.exists(), result.stderr
        assert result.stderr == ("gti: GTI_MACRO_CACHE_BYTES must be a whole number from 0 to "
                                 f"18446744073709551615, not '{bad}'\n"), result.stderr
finally:
    for root in roots["free"] + roots["bound"]:
        shutil.rmtree(root, ignore_errors=True)
