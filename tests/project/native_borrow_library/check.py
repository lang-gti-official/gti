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
root = "src/library.gti"
library-profile = "package"
"""
start = """export module counts;
import std.functional;
import std.vector;
mut std::vector<int32_t> all{};
export using Hook = () -> void;
extern "C" { void take(Hook run); Hook swap_hook(Hook run); void poke(); }
export class Job { public: Job() = default; virtual int32_t run() { return 1; } virtual int32_t&<a> pick<lifetime a>(int32_t&<a> one) { return one; } };
export using Call = std::function<int32_t()>;
class Grow { public: Grow() = default; ~Grow() { all.push_back(4); } };
void grow() { all.push_back(4); }
export void more() { grow(); }
"""
accepted = {
    # The memory that a vector takes comes from C, which calls nothing back.
    "grow_after": "int32_t f() { int32_t first = all[0u64]; all.push_back(first); return all[1u64]; }",
    "pointer_before": "int32_t f(Hook run) { unsafe { run(); } int32_t& first = all[0u64]; return first; }",
    "virtual_before": "int32_t f(Job& job) { int32_t n = job.run(); int32_t& first = all[0u64]; return first + n; }",
    # A function that C kept can change the vector, but nothing is lent then.
    "kept_callback_after": "int32_t f() { int32_t first = all[0u64]; poke(); return first; }",
    "kept_callback_in_loop": "int32_t f() { mut int32_t n = 0; while (!all.empty() && n < 3) { poke(); n = n + 1; } return n; }",
    "kept_callback_in_helper": "void pump() { poke(); } export int32_t f() { int32_t first = all[0u64]; pump(); return first; }",
    "callback_to_c_after": "int32_t f() { int32_t first = all[0u64]; unsafe { take(grow); } return first; }",
    "callback_to_c_before": "int32_t f(Hook run) { unsafe { take(run); } int32_t& first = all[0u64]; return first; }",
    "callback_replaced": "int32_t f() { all.push_back(4); unsafe { [[discard]] swap_hook(grow); } return all[0u64]; }",
    # Either can lend what it was given, never a global that can change.
    "virtual_lends": "int32_t f(Job& job, int32_t& n) { int32_t first = all[0u64]; int32_t& one = job.pick(n); return first + one; }",
    "function_before": "int32_t f(mut Call& run) { int32_t n = run(); int32_t& first = all[0u64]; return first + n; }",
    "function_lends": "int32_t f(std::function_ref<int32_t(int32_t)> pick) { int32_t first = all[0u64]; return first + pick(first); }",
    # The block answers for a function that C kept, as in Rust.
    "vouched": "int32_t f() { int32_t& first = all[0u64]; unsafe { poke(); } return first; }",
}
rejected = {
    "grow_while_lent": "int32_t f() { int32_t& first = all[0u64]; all.push_back(4); return first; }",
    "grow_in_helper": "int32_t f() { int32_t& first = all[0u64]; grow(); return first; }",
    "grow_after_vouched": "int32_t f() { int32_t& first = all[0u64]; unsafe { poke(); } grow(); return first; }",
    "destructor_while_lent": "int32_t f() { mut int32_t r = 0; int32_t& first = all[0u64]; { Grow g{}; } r = first; return r; }",
    "virtual_lends_the_global": "int32_t f(Job& job) { int32_t& one = job.pick(all[0u64]); all.push_back(4); return one; }",
    "grow_beside_unknown": "int32_t f(Job& job) { int32_t& first = all[0u64]; int32_t n = job.run(); all.push_back(n); return first; }",
    "global_lent_for_good": "int32_t& f() { return all[0u64]; }",
}
def build(name, body):
    package = Path(name)
    (package / "src").mkdir(parents=True)
    (package / "gti.toml").write_text(manifest)
    (package / "src/library.gti").write_text(start + "export " + body + "\n")
    return subprocess.run([compiler, "build", "--progress=never"], cwd=package,
                          env=native, capture_output=True, text=True,
                          timeout=timeout)

for name, body in accepted.items():
    result = build(name, body)
    assert result.returncode == 0, (name, result.stderr)
def refused(result, name):
    errors = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    assert result.returncode != 0 and errors and errors <= {
        "GTI-S2017", "GTI-S2045", "GTI-S2145"}, (name, result.stderr)

for name, body in rejected.items():
    refused(build(name, body), name)
