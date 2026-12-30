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
# Which code such a call runs is chosen by the program that uses the library:
# the library builds, one program is fine, and the other is an error.
quiet_job = "class Mine : public Job { public: Mine() = default; int32_t run() override { return 2; } };\n"
loud_job = "class Mine : public Job { public: Mine() = default; int32_t run() override { more(); return 2; } };\n"
job_main = "int main() { Mine job{}; return f(job); }"
hook_quiet = "void hook() {}\n"
hook_loud = "void hook() { more(); }\n"
hook_main = "int main() { return f(hook); }"
kept = 'extern "C" { void take(Hook run); }\n'
kept_main = "int main() { unsafe { take(hook); } return f(); }"
call_main = "int main() { mut Call run{[]() -> int32_t { %s return 1; }}; return f(run); }"
ref_main = "int main() { auto run = [](int32_t n) -> int32_t { %s return n; }; return f(std::function_ref<int32_t(int32_t)>(run)); }"
left_to_program = {
    "pointer_while_lent": (
        "int32_t f(Hook run) { int32_t& first = all[0u64]; unsafe { run(); } return first; }",
        hook_quiet + hook_main, hook_loud + hook_main),
    "virtual_while_lent": (
        "int32_t f(Job& job) { int32_t& first = all[0u64]; int32_t n = job.run(); return first + n; }",
        quiet_job + job_main, loud_job + job_main),
    "virtual_while_it_lends_the_global": (
        "int32_t f(Job& job) { int32_t& one = job.pick(all[0u64]); int32_t n = job.run(); return one + n; }",
        quiet_job + job_main, loud_job + job_main),
    "function_while_lent": (
        "int32_t f(mut Call& run) { int32_t& first = all[0u64]; int32_t n = run(); return first + n; }",
        call_main % "", call_main % "more();"),
    "function_ref_while_lent": (
        "int32_t f(std::function_ref<int32_t(int32_t)> pick) { int32_t& first = all[0u64]; int32_t n = pick(1); return first + n; }",
        ref_main % "", ref_main % "more();"),
    "unknown_callback_to_c": (
        "int32_t f(Hook run) { int32_t& first = all[0u64]; unsafe { take(run); } return first; }",
        hook_quiet + hook_main, hook_loud + hook_main),
    "kept_callback": (
        "int32_t f() { int32_t& first = all[0u64]; poke(); return first; }",
        kept + hook_quiet + kept_main, kept + hook_loud + kept_main),
    "kept_callback_for_each": (
        "int32_t f() { mut int32_t n = 0; for (int32_t& one : all) { poke(); n = n + one; } return n; }",
        kept + hook_quiet + kept_main, kept + hook_loud + kept_main),
    "kept_callback_lent_in_helper": (
        "void pump() { poke(); } export int32_t f() { int32_t& first = all[0u64]; pump(); return first; }",
        kept + hook_quiet + kept_main, kept + hook_loud + kept_main),
    # No program can be fine: the library gives C the function itself.
    "callback_to_c": (
        "int32_t f() { int32_t& first = all[0u64]; unsafe { take(grow); } return first; }",
        None, "int main() { return f(); }"),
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

client = """manifest-version = 1
[package]
name = "client"
version = "0.1.0"
[dependencies]
counts = { path = "../%s" }
[targets.client]
kind = "executable"
root = "main.gti"
"""
for name, (body, fine, wrong) in left_to_program.items():
    result = build(name, body)
    assert result.returncode == 0, (name, result.stderr)
    for kind, text in (("fine", fine), ("wrong", wrong)):
        if text is None:
            continue
        package = Path(name + "_" + kind)
        package.mkdir()
        (package / "gti.toml").write_text(client % name)
        (package / "main.gti").write_text(
            "import counts;\nimport std.functional;\n" + text + "\n")
        # Nothing defines the C functions, so the program is not linked.
        result = subprocess.run([compiler, "check"], cwd=package, env=native,
                                capture_output=True, text=True, timeout=timeout)
        if kind == "wrong":
            refused(result, package.name)
        else:
            assert result.returncode == 0, (package.name, result.stderr)
