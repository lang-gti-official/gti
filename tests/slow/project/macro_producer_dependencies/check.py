"""Check proof hits, separate from invocation replay and native image hits."""
from collections import Counter
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys

namespace = secrets.token_hex(32)
env = dict(os.environ, GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1",
           GTI_MACRO_CACHE_NAMESPACE=namespace)
scale = max(1, float(os.environ.get("GTI_TEST_TIME_SCALE", "1")))


def replace(name, old, new):
    path = Path(name)
    text = path.read_text()
    assert text.count(old) == 1, (name, old)
    path.write_text(text.replace(old, new))


def run(label, result, *expected, compare=False, sibling=False):
    options = {**env, "GTI_EDIT_COMPARE": "1"} if compare else env
    process = subprocess.run([sys.argv[1], "run", "app", "-v", "--offline",
                              "--color=never", "--progress=never"], env=options,
                             text=True, capture_output=True, timeout=60 * scale)
    log = process.stderr + process.stdout
    assert process.returncode == result, (label, process.returncode, log[-3000:])
    if compare:
        assert "diagnostics and inventory equal a whole build" in log, log[-1800:]
    state = dict(re.findall(r"^macro-proof request=(\d+) state=\w+ staged=(\d)", log, re.M))
    calls = re.findall(r"^macro-request request=(\d+) .*? name=(\w+) ", log, re.M)
    prepared = Counter(name for request, name in calls if state[request] == "1")
    assert prepared == Counter(expected), (label, prepared, expected, log[-3000:])
    count = re.findall(r"^gti: work: macro .*?\bprepared=(\d+) ", log, re.M)
    assert count == [str(len(expected))], (label, count, expected)
    active = {"choose", "keep"} | ({"twin", "offset"} if sibling else set())
    assert {name for _, name in calls} == active | set(expected), (label, calls)


def check_locations():
    # Compare the complete diagnostic, including the invocation chain and
    # definition-site note, against a build with both proof stores disabled.
    path = Path("main.gti")
    valid = path.read_text()
    bad = valid.replace("choose!({4})", "choose!({unknown_name})")
    for lines in (1, 4):
        path.write_text("// move\n" * lines + bad)
        reports = []
        for fresh in (False, True):
            args = [sys.argv[1], "build", "app", "--offline", "--color=never", "--progress=never"]
            options = {**env, "GTI_EDIT_COMPARE": "1"}
            if fresh:
                args.append("--no-cache")
                options = {**env, "GTI_MACRO_DISABLE_CACHE": "1"}
            proc = subprocess.run(args, text=True, capture_output=True,
                                  timeout=60 * scale, env=options)
            assert proc.returncode == 65, proc.stderr[-2000:]
            log = proc.stdout + proc.stderr
            if not fresh:
                assert "state=hit staged=0" in log and " staged=1 " not in log
            report = [line for line in log.splitlines()
                      if not line.startswith(("macro-", "gti: work:", "gti: cache "))]
            assert any(f"main.gti:{3 + lines}:34: error[GTI-S2001]" in line for line in report), report
            assert any("selection.gti:10:39: note:" in line for line in report), report
            reports.append(report)
        assert reports[0] == reports[1], reports
    path.write_text(valid)


try:
    number = Path("number.txt")
    number.write_text("4")
    run("cold", 23, "choose", "keep")
    replace("main.gti", '"alpha"', '"first edit"')
    run("first edit", 23, compare=True)
    replace("main.gti", '"first edit"', '"again"')
    run("second edit", 23, compare=True)
    replace("main.gti", "choose!({4})", "choose!({8})")
    run("different invocation", 27, compare=True)
    replace("main.gti", "choose!({8})", "choose!({4})")
    check_locations()
    # Change both the invocation order and the set of completed bodies.
    replace("main.gti", "constexpr int between() { return 3; }\n", "")
    replace("main.gti", "int ordinary()", "constexpr int before() { return 1; }\nint ordinary()")
    replace("main.gti", "choose!({5}) + keep!({1})", "keep!({1}) + choose!({5})")
    run("other declarations finish first", 23)
    # A new argument introduces an extra, initially missing input. Its
    # appearance invalidates the newer project proof even though the
    # original shared proof has never observed this path.
    replace("main.gti", "keep!({2})", "keep!({9})")
    run("additional read", 28)
    Path("other.txt").write_text("5")
    run("additional read changed", 24, "keep")
    replace("main.gti", "keep!({9})", "keep!({2})")
    run("same caller", 23)
    replace("helper.gti", "return 1;", "return 2;")
    run("selected helper", 29, "choose")
    replace("helper.gti", "increment = 1", "increment = 0")
    run("constant", 23, "choose")
    with Path("helper.gti").open("a") as source:
        source.write("export constexpr int candidate(int x) { return x + 2; }\n")
    run("new better match", 29, "choose")
    with Path("helper.gti").open("a") as source:
        source.write("export constexpr int optional_adjust(int x) { return x; }\n")
    run("newly successful lookup", 32, "choose")
    replace("selection.gti", 'literal("8"', 'literal("6"')
    run("macro body", 26, "choose")
    number.unlink()
    run("file disappears", 21, "keep")
    number.write_text("8")
    run("missing file appears", 34, "keep")
    number.write_text("5")
    run("file contents", 28, "keep")
    # A file-backed expansion supplies an earlier, already evaluated
    # declaration. Neither the later macro nor its helper reads a file.
    replace("helper.gti", "module helper;", 'module helper;\nimport "asset.gti";')
    replace("helper.gti", "increment = 0;", "increment = offset!({0});")
    replace("selection.gti", "(Found<T>) { return 4;", "(Found<T>) { return 2;")
    offset = Path("offset.txt")
    offset.write_text("0")
    run("prior declaration", 25, "offset", "choose")
    offset.write_text("1")
    run("prior expansion changes a constant", 31, "offset", "choose")
    # Distinct procedural definitions can share a module. No invocation
    # within that module can call its sibling's executable body.
    with Path("selection.gti").open("a") as source:
        source.write("""
export #macro(proc) std::syntax::expr twin(std::syntax::tokens input) {
    auto at = std::syntax::location(input, 1u64, 2u64);
    return std::syntax::parse(std::syntax::literal("3", at));
}
""")
    replace("main.gti", "return ordinary()", "return twin!({0}) + ordinary()")
    run("sibling declaration", 34, "choose", "twin", sibling=True)
    replace("selection.gti", 'literal("3"', 'literal("5"')
    run("sibling body", 36, "twin", sibling=True)
    replace("selection.gti", 'literal("7"', 'literal("6"')
    run("first body", 33, "choose", sibling=True)
finally:
    for kind in ("producers", "libraries", "expansions"):
        root = Path(pwd.getpwuid(os.geteuid()).pw_dir) / (".gti-macro-" + kind + "-v1")
        shutil.rmtree(root / namespace, ignore_errors=True)
