"""Check proof hits, separate from invocation replay and native image hits.

Saved producers are the subject, and a build that enforces the lifetime check
has none. So the earlier checker makes these builds, and an enforcing build of
each edited project, in a folder of its own, has to have the same result."""
from collections import Counter
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import subprocess
import sys
import tempfile

namespace = secrets.token_hex(32)
env = dict(os.environ, GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_REPLAY="1",
           GTI_MACRO_CACHE_NAMESPACE=namespace, GTI_NATIVE_BORROW_CHECK="0")
scale = max(1, float(os.environ.get("GTI_TEST_TIME_SCALE", "1")))


def replace(name, old, new):
    path = Path(name)
    text = path.read_text()
    assert text.count(old) == 1, (name, old)
    path.write_text(text.replace(old, new))


def enforced(label, result):
    """An enforcing build of the project as it is now, after those of the
    earlier edits."""
    copy = Path("enforced")
    copy.mkdir(exist_ok=True)
    for path in copy.iterdir():
        if path.suffix in (".gti", ".toml", ".txt") and not Path(path.name).exists():
            path.unlink()
    for path in Path().iterdir():
        if path.suffix in (".gti", ".toml", ".txt"):
            shutil.copy2(path, copy)
    if Path("lib").exists():
        shutil.copytree("lib", copy / "lib", dirs_exist_ok=True, ignore=shutil.ignore_patterns("build"))
    process = subprocess.run([sys.argv[1], "run", "app", "-v", "--offline",
                              "--color=never", "--progress=never"], cwd=copy,
                             env=dict(env, GTI_NATIVE_BORROW_CHECK="1"),
                             text=True, capture_output=True, timeout=60 * scale)
    log = process.stderr + process.stdout
    assert process.returncode == result, (label, "enforcing", process.returncode, log[-3000:])
    assert not re.search(r"^macro-proof .* state=hit ", log, re.M), (label, log[-3000:])


def run(label, result, *expected, compare=False, active=None):
    options = {**env, "GTI_EDIT_COMPARE": "1"} if compare else env
    process = subprocess.run([sys.argv[1], "run", "app", "-v", "--offline",
                              "--color=never", "--progress=never"], env=options,
                             text=True, capture_output=True, timeout=60 * scale)
    log = process.stderr + process.stdout
    assert process.returncode == result, (label, process.returncode, log[-3000:])
    if compare:
        assert "diagnostics and inventory equal a whole build" in log, log[-1800:]
    state = dict(re.findall(r"^macro-proof request=(\d+) state=\w+ staged=(\d)", log, re.M))
    calls = re.findall(r"^macro-request request=(\d+) .*? name=(\S+) ", log, re.M)
    prepared = Counter(name for request, name in calls if state[request] == "1")
    assert prepared == Counter(expected), (label, prepared, expected, log[-3000:])
    count = re.findall(r"^gti: work: macro .*?\bprepared=(\d+) ", log, re.M)
    assert count == [str(len(expected))], (label, count, expected)
    if active is None:
        active = {"choose", "keep"}
    assert {name for _, name in calls} == active | set(expected), (label, calls)
    enforced(label, result)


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


def check_depth(minimum, declaration_line):
    # offset runs at top level first. The same executable used one level
    # deeper must see the smaller budget, on both a cold and a warm run.
    for depth, code in ((minimum - 1, 65), (minimum, 0)):
        reports = []
        for mode in ("interpreter", "aot", "aot"):
            args = [sys.argv[1], "main.gti", "--emit-mir", "-o", os.devnull,
                    "--color=never", "--constexpr-depth=" + str(depth)]
            result = subprocess.run(args, text=True, capture_output=True, timeout=60 * scale,
                                    env=dict(env, GTI_MACRO_ENGINE=mode))
            assert result.returncode == code, result.stderr[-2000:]
            report = [line for line in result.stderr.splitlines()
                      if re.match(r"\S+:\d+:\d+: (error|note|warning|hint)", line)]
            if code:
                assert any("selection.gti:9:106: error[GTI-S2124]" in line for line in report), report
                assert any(f"asset.gti:{declaration_line}:39: note:" in line for line in report), report
            reports.append(report)
        assert reports[0] == reports[1] == reports[2], reports


def nested(early):
    # The outer generic asks for a file-backed expansion while staging.
    # One order discovers deferred helpers there. The other has a complete
    # producer from an earlier, shallower invocation.
    Path("number.txt").write_text("4")
    Path("offset.txt").write_text("0")
    replace("selection.gti", 'import "helper.gti";', 'import "helper.gti";\nimport "asset.gti";')
    replace("selection.gti", "return candidate(true);", "return candidate(true) + offset!({0});")
    replace("main.gti", 'import "selection.gti";', 'import "asset.gti";\nimport "selection.gti";')
    replace("main.gti", "return ordinary()", "return offset!({0}) + ordinary()")
    if early:
        replace("main.gti", "int ordinary()", "int early() { return offset!({0}); }\nint ordinary()")
        check_depth(4, 5)
        # A third level prepares choose again if either the constant inside
        # offset or its native execution loses the observed call depth.
        replace("asset.gti", "export #macro", """constexpr int plus_one(int n) { return n + 1; }
constexpr int amount<T>() {
    if constexpr (plus_one(int(sizeof(T))) > 0) { return 4; }
    else { return 1; }
}
export #macro""")
        replace("asset.gti", "auto file =", "int m = amount<int>();\n    auto file =")
        replace("asset.gti", "if (!file)", "if (m != 4 || !file)")
        replace("sibling.gti", "export #macro", """import "selection.gti";
constexpr int subtotal<T>() {
    if constexpr (int(sizeof(T)) > 0) { return choose!({4}); }
    else { return 0; }
}
export #macro""")
        replace("sibling.gti", "auto file =", "int st = subtotal<int>();\n    auto file =")
        replace("sibling.gti", "if (file)", "if (st != 0 && file)")
        check_depth(5, 10)
    active = {"offset", "choose", "keep"}
    run("nested cold", 23, *sorted(active), active=active)
    replace("main.gti", "alpha", "beta")
    run("nested warm", 23, active=active)
    Path("offset.txt").write_text("1")
    changed = ("offset", "choose", "keep") if early else ("offset", "choose")
    run("nested file", 30, *changed, active=active)
    replace("main.gti", "beta", "gamma")
    run("nested repeat", 30, active=active)


def qualified():
    # A late import and a reopened namespace move with the first body.
    # The selected definitions are otherwise independent.
    Path("selection.gti").write_text("""export module selection;
import std.syntax;
export namespace widgets {
    export namespace tags {
        export #macro(proc) std::syntax::expr left(std::syntax::tokens input) {
            auto at = std::syntax::location(input, 1u64, 2u64);
            return std::syntax::parse(std::syntax::literal("3", at));
        }
    }
}
import "helper.gti";
export namespace widgets {
    export namespace tags {
        export #macro(proc) std::syntax::expr right(std::syntax::tokens input) {
            auto at = std::syntax::location(input, 1u64, 2u64);
            return std::syntax::parse(std::syntax::literal("8", at));
        }
    }
}
""")
    Path("main.gti").write_text("""import "selection.gti";
int main() { return widgets::tags::left!({0}) + widgets::tags::right!({0}); }
""")
    left, right = "widgets::tags::left", "widgets::tags::right"
    pair = {left, right}
    run("qualified", 11, left, right, active=pair)
    replace("selection.gti", 'literal("8"', 'literal("7"')
    run("second namespace", 10, right, active=pair)
    replace("selection.gti", 'literal("3"', 'literal(\n                "55"')
    run("move import and namespace", 62, left, active=pair)
    replace("selection.gti", 'import "helper.gti";', 'import "sibling.gti";')
    run("change import", 62, left, right, active=pair)


def package():
    Path("lib/src").mkdir(parents=True)
    Path("lib/gti.toml").write_text("""manifest-version = 1
[package]
name = "scale"
version = "1.0.0"
[targets.scale]
kind = "gti-library"
root = "src/lib.gti"
library-profile = "package"
""")
    Path("lib/src/lib.gti").write_text("""export module scale;
import std.syntax;
export int twice(int value) { return value * 2; }
export #macro(proc) std::syntax::expr factor(std::syntax::tokens input) {
    auto at = std::syntax::location(input, 1u64, 2u64);
    return std::syntax::parse(std::syntax::literal("3", at));
}
""")
    replace("gti.toml", "[targets.app]", '[dependencies]\nscale = { path = "lib" }\n[targets.app]')
    Path("main.gti").write_text("""import "selection.gti";
import scale;
int main() {
    auto message = "alpha";
    return choose!({4}) + twice(factor!({1}));
}
""")
    active = {"choose", "factor"}
    run("package cold", 10, "choose", "factor", active=active)
    replace("main.gti", "alpha", "beta")
    run("package warm", 10, active=active)
    replace("lib/src/lib.gti", 'literal("3"', 'literal("5"')
    run("package macro", 14, "factor", active=active)
    replace("lib/src/lib.gti", "value * 2", "value * 3")
    run("package source", 19, "factor", active=active)
    replace("main.gti", "import scale;", "import scale;\nimport std.macro;")
    run("caller services", 19, active=active)


try:
    original = Path.cwd()
    for scenario in (lambda: nested(False), lambda: nested(True), package, qualified):
        with tempfile.TemporaryDirectory() as directory:
            for source in [original / "gti.toml", *original.glob("*.gti")]:
                shutil.copy2(source, directory)
            os.chdir(directory)
            try:
                scenario()
            finally:
                os.chdir(original)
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
    siblings = {"choose", "keep", "twin", "offset"}
    run("sibling declaration", 34, "choose", "twin", active=siblings)
    replace("selection.gti", 'literal("3"', 'literal("5"')
    run("sibling body", 36, "twin", active=siblings)
    replace("selection.gti", 'literal("7"', 'literal("6"')
    run("first body", 33, "choose", active=siblings)
    replace("selection.gti", 'literal("5"', 'literal("45"')
    run("longer last sibling", 73, "twin", active=siblings)
    chosen = 'if (n == 3) return std::syntax::parse(std::syntax::literal("'
    replace("selection.gti", chosen + '6"', chosen + '12"')
    run("longer first sibling", 91, "choose", active=siblings)
    replace("selection.gti", "int n = selected", "// first body\n    int n = selected")
    run("line in first sibling", 91, "choose", active=siblings)
finally:
    for kind in ("producers", "libraries", "expansions"):
        root = Path(pwd.getpwuid(os.geteuid()).pw_dir) / (".gti-macro-" + kind + "-v1")
        shutil.rmtree(root / namespace, ignore_errors=True)
