"""A library that lends its own changeable global, in enforcing mode."""
import os
from pathlib import Path
import re
import subprocess
import sys

compiler = str(Path(sys.argv[1]).resolve())
timeout = 60 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
native = dict(os.environ, GTI_NATIVE_BORROW_CHECK="1")
manifest = """manifest-version = 1
[package]
name = "counts"
version = "0.1.0"
[targets.counts]
kind = "gti-library"
root = "library.gti"
library-profile = "package"
"""
start = """export module counts;
import std.functional;
import std.vector;
mut std::vector<int32_t> all{};
export using Hook = () -> void;
extern "C" { void take(Hook run); void poke(); }
export class Job { public: Job() = default; virtual int32_t run() { return 1; } };
class Grow { public: Grow() = default; ~Grow() { all.push_back(4); } };
void grow() { all.push_back(4); }
"""
accepted = {
    # The memory that a vector takes comes from C, which calls nothing back.
    "grow_after": "int32_t f() { int32_t first = all[0u64]; all.push_back(first); return all[1u64]; }",
    "pointer_before": "int32_t f(Hook run) { unsafe { run(); } int32_t& first = all[0u64]; return first; }",
    "virtual_before": "int32_t f(Job& job) { int32_t n = job.run(); int32_t& first = all[0u64]; return first + n; }",
    # The block answers for a function that C kept, as in Rust.
    "vouched": "int32_t f() { int32_t& first = all[0u64]; unsafe { poke(); } return first; }",
}
rejected = {
    "grow_while_lent": "int32_t f() { int32_t& first = all[0u64]; all.push_back(4); return first; }",
    "grow_in_helper": "int32_t f() { int32_t& first = all[0u64]; grow(); return first; }",
    "grow_after_vouched": "int32_t f() { int32_t& first = all[0u64]; unsafe { poke(); } grow(); return first; }",
    "pointer_while_lent": "int32_t f(Hook run) { int32_t& first = all[0u64]; unsafe { run(); } return first; }",
    "virtual_while_lent": "int32_t f(Job& job) { int32_t& first = all[0u64]; int32_t n = job.run(); return first + n; }",
    "destructor_while_lent": "int32_t f() { mut int32_t r = 0; int32_t& first = all[0u64]; { Grow g{}; } r = first; return r; }",
    "callback_to_c": "int32_t f() { int32_t& first = all[0u64]; unsafe { take(grow); } return first; }",
    "unknown_callback_to_c": "int32_t f(Hook run) { int32_t& first = all[0u64]; unsafe { take(run); } return first; }",
    # Another package can have given C a function that grows the vector.
    "kept_callback": "int32_t f() { int32_t& first = all[0u64]; poke(); return first; }",
}

def build(name, body):
    package = Path(name)
    package.mkdir()
    (package / "gti.toml").write_text(manifest)
    (package / "library.gti").write_text(start + "export " + body + "\n")
    return subprocess.run([compiler, "build", "--progress=never"], cwd=package,
                          env=native, capture_output=True, text=True,
                          timeout=timeout)

for name, body in accepted.items():
    result = build(name, body)
    assert result.returncode == 0, (name, result.stderr)
for name, body in rejected.items():
    result = build(name, body)
    errors = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    assert result.returncode != 0 and errors and errors <= {
        "GTI-S2017", "GTI-S2045", "GTI-S2145"}, (name, result.stderr)
