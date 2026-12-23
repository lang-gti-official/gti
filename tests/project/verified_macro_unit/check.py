"""Compare distinct compiler processes. Only the driver can observe this boundary."""

import os
from pathlib import Path
import re
import subprocess
import sys

compiler = sys.argv[1]
main, library, caller, graph, leaf = map(
    Path, ["main.gti", "library.gti", "caller.gti", "graph.gti", "leaf.gti"]
)


def compile_unit(source, *flags, failure=None, llvm=False):
    command = [compiler, str(source), *flags, "--emit-llvm" if llvm else "--emit-mir", "-o", "output"]
    result = subprocess.run(
        command, capture_output=True, text=True,
        # The checks below count the interpreter's own runs (macro-run).
        env=dict(os.environ, GTI_MACRO_ENGINE="interpreter", GTI_TRACE_MACRO_UNITS="1"),
    )
    log = result.stderr
    assert result.returncode == (65 if failure else 0), log
    if failure:
        assert failure in log, log
    return log


def producer(log, count=1):
    ids = re.findall(r"^macro-unit \S+ ([a-f0-9]{64}) tokens ", log, re.M)
    assert len(ids) == 1, log
    runs = re.findall(r"^macro-run (\S+) steps=[1-9]\d*$", log, re.M)
    assert runs == ids * count, log
    return ids[0]


def changed(path, old, new, source=caller, **options):
    original = path.read_text()
    assert original.count(old) == 1
    try:
        path.write_text(original.replace(old, new))
        return compile_unit(source, **options)
    finally:
        path.write_text(original)


first = compile_unit(main)
key = producer(first, 2)
assert re.findall(r"^macro-member (.*)$", first, re.M) == ["choose", "shift"]
assert producer(compile_unit(main), 2) == key
assert producer(changed(main, "{7}", "{23}", main), 2) == key
# Changing only the input to an existing captured spelling skips execution.
assert producer(changed(main, "{7}", "{local}", main)) == key
assert producer(changed(main, "int main()", "int unrelated() {return 0;}\n\nint main()", main), 2) == key
# Shift the application's class, source and function numbering.
Path("unrelated.gti").write_text(
    "export module unrelated; export struct Extra { int field; }; "
    "export int irrelevant(int x) { return x; }"
)
more = changed(main, 'import "library.gti";',
               'import "unrelated.gti";\nimport "library.gti";', main)
assert producer(more, 2) == key
assert producer(changed(library, "value * 3", "value * 4", main, failure="bad arithmetic"), 2) != key
assert producer(compile_unit(main, "-O2"), 2) != key
changed(main, "{local}", "{missing}", main, failure="Undefined name 'missing'")
unused = changed(main, "choose!({local}) + choose!({7})", "local", main)
assert "macro-unit" not in unused and "macro-run" not in unused, unused

# Only main needs a GTI body. Neither the private helper nor the syntax ABI
# should occur in the application's LLVM definitions or runtime calls.
compile_unit(main, llvm=True)
ir = Path("output").read_text()
assert ir.count("!gti.source ") == 1 and "library.gti" not in ir and "syntax" not in ir

closure = compile_unit(caller)
base = producer(closure)
members = re.findall(r"^macro-member (.*)$", closure, re.M)
assert sorted(members) == sorted(["inspect", "shared", "classify", "classify",
                                   "even", "odd", "hidden", "leaf_value"]), closure
assert "constructors=1 destructors=1 restrictions=0" in closure
assert producer(changed(graph, "return 32;", "return 42;")) == base
assert producer(changed(graph, "return 1; }\nexport #macro", "return 2; }\nexport #macro")) != base
assert producer(changed(graph, "classify<uint64_t>", "classify<uint32_t>")) != base
assert producer(changed(leaf, "return bias;", "return bias + 1;")) != base
assert producer(changed(leaf, "bias = 2", "bias = 4")) != base
assert producer(compile_unit(caller, "-D", "ENLARGE")) != base
Path("twin.gti").write_text(leaf.read_text())
assert producer(changed(graph, '"leaf.gti"', '"twin.gti"')) != base
failed = changed(caller, "{7}", "{7,8}", failure="caller.gti:2:29: error[GTI-S2124]: untaken")
assert producer(failed) == base
cleanup = changed(graph, "guard{3}", "guard{-1}", failure="Division by zero")
assert "graph.gti:19:63: note: Evaluation stopped here." in cleanup, cleanup

lazy = changed(graph, "constexpr int hidden()", "int hidden()")
assert "macro-restriction unavailable-function" in lazy and producer(lazy) != base

# Dynamic index selections are allocated in semantic analysis order. Both
# caller import orders must yield one producer and two distinct executions.
use, storage = Path("use.gti"), Path("storage.gti")
imports = 'import "storage.gti";\nimport std.string;'
key = producer(compile_unit(use), 2)
for module in ("string", "vector", "io"):
    dependency = f"import std.{module};"
    for order in [(dependency, 'import "storage.gti";'), ('import "storage.gti";', dependency)]:
        reordered = changed(use, imports, "\n".join(order), use)
        assert producer(reordered, 2) == key, order
# Even an element unread by either invocation belongs to the producer.
assert producer(changed(storage, "{3,5,7}", "{3,5,8}", use), 2) != key
assert producer(changed(storage, "table[i]", "table[0]", use,
                        failure="wrong element"), 2) != key
