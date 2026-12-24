"""Force complete worker executions and compare to independent interpretation.

GTI_TEST_RESIDENT selects resident libraries off (one fresh worker per
request, the default) or on (the aot default: requests share a worker that
keeps the image loaded); the expectations of each are stated for it."""

import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import threading
import time

compiler = sys.argv[1]
main = Path("main.gti")
library = Path("library.gti")
source = main.read_text()
producer = library.read_text()
output = Path("worker-result")
trace = os.environ.get("GTI_WORKER_TEST_LOG")
worker = re.compile(
    r"^macro-worker request=(\d+) pid=(\d+) parent=(\d+) "
    r"entry=gti_macro_syntax_v17_([a-f0-9]{64})_1 image=([a-f0-9]{64}) "
    r"binding=([a-f0-9]{64})( resident=1)?$", re.M,
)
RESIDENT = "off"


def invoke(case, engine, *flags, expected=None, error=None, interrupt=False):
    output.unlink(missing_ok=True)
    command = [compiler, str(main), "-o", str(output), *flags]
    if expected is None:
        command.append("--emit-mir")
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_RESIDENT=RESIDENT,
               GTI_MACRO_RESIDENT_IDLE="0")
    killed = []
    retried = stops = None
    with subprocess.Popen(command, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True) as p:
        if interrupt:
            # A loaded worker enters a long checked helper on this input.
            # Watch only this compiler's first worker, never an unrelated PID.
            # A resident worker's request runs again on a fresh worker, which
            # enters the same helper: that one is stopped too.
            # Under GTI_COMPILER_VALIDATION a resident failure is never
            # retried: the request fails as a one-shot one would.
            retried = RESIDENT == "on" and not os.environ.get("GTI_COMPILER_VALIDATION")
            stops = 2 if retried else 1

            def stop_worker():
                for line in iter(p.stderr.readline, ""):
                    lines.append(line)
                    m = worker.match(line)
                    if m and len(killed) < stops and int(m[3]) == p.pid and \
                            (not killed or m[1] == killed[0]):
                        pid = int(m[2])
                        time.sleep(0.03)
                        os.kill(pid, signal.SIGKILL)
                        killed.append(m[1])

            lines = []
            reader = threading.Thread(target=stop_worker)
            reader.start()
            try:
                p.wait(timeout=20)
            finally:
                if p.poll() is None:
                    p.kill()
                reader.join(timeout=5)
            log = "".join(lines)
        else:
            try:
                _, log = p.communicate(timeout=30)
            finally:
                if p.poll() is None:
                    p.kill()
    if trace:
        with Path(trace).open("a") as f:
            print(case, engine, command, p.returncode, log, file=f)
    assert p.returncode == (65 if error else 0), log
    if error:
        assert error in log and not output.exists(), log
    elif expected is not None:
        assert subprocess.run([str(output.absolute())], timeout=5).returncode == expected, log
    if interrupt:
        assert len(killed) == stops and "macro-native request=" + killed[0] + " " not in log, log
        # A kill from outside is a host that could not run the request,
        # never a native refusal.
        assert log.count("macro-host-unavailable engine=aot reason=") == 1, log
        assert len(worker.findall(log)) == 1 + stops and log.count("macro-native ") == 1, log
        assert re.search(r"engine=aot steps=[1-9]\d+ failure=0", log), log
        if retried:
            # The resident attempt was retried once, on a one-shot worker.
            first, retry, after = worker.findall(log)
            assert first[6] and not retry[6] and after[6], log
            assert log.count("gti: resident macro worker failed (procedural worker killed by "
                             "signal 9 (SIGKILL)); request " + killed[0] + " retried") == 1, log
            assert "resident macro defect" not in log, log
    else:
        # Resident: every native execution is on a resident worker.
        assert all(bool(m[6]) == (RESIDENT == "on") for m in worker.findall(log)), log
    return log


def compare(case, steps, *flags, expected=None, error=None, grammar="tokens"):
    ref = invoke(case, "interpreter", *flags, expected=expected, error=error)
    native = invoke(case, "aot", *flags, expected=expected, error=error)
    attempts = worker.findall(native)
    count = len(steps)
    assert len(attempts) == count and not worker.search(ref), native
    for field in (0, 5):
        assert len({call[field] for call in attempts}) == count, native
    # Off: a fresh worker for each request. On: one worker, the image loaded once.
    assert len({call[1] for call in attempts}) == (count if RESIDENT == "off" else 1), native
    libraries = re.findall(r"^macro-library .* loads=(\d) executions=1 published=\d"
                           r"(?: resident_hits=(\d) .* mode=(\w+) resident_key=[0-9a-f]{64})?$", native, re.M)
    assert len(libraries) == count, native
    if RESIDENT == "off":
        assert all(row == ("1", "", "") for row in libraries), native
    else:
        assert [(row[0], row[1]) for row in libraries] == \
            [("1", "0")] + [("0", "1")] * (count - 1) and {row[2] for row in libraries} == {"on"}, native
    keys = re.findall(r"^macro-unit \w+ ([0-9a-f]{64}) " + grammar + " ", native, re.M)
    assert len(keys) == 1 and all(c[3] == keys[0] and c[1] != c[2] for c in attempts), native
    pairs = [(a[0], a[3]) for a in attempts]
    requests = re.findall(r"^macro-request request=(\d+) producer=(\w+) name=\S+ engine=aot ", native, re.M)
    outcomes = re.findall(r"^macro-outcome request=(\d+) producer=(\w+) ", native, re.M)
    assert pairs == requests == outcomes, native
    actual = re.findall(r"^macro-native request=(\d+) calls=1 services=\d+ steps=(\d+)", native, re.M)
    assert actual == [(a[0], str(n)) for a, n in zip(attempts, steps)], native
    assert "macro-run " not in native and "macro-replay" not in native, native
    assert "engine=interpreter" not in native and "engine=orc" not in native, native
    assert re.findall(r"^macro-run \S+ steps=(\d+)", ref, re.M) == list(map(str, steps)), ref

    def records(log):
        return re.findall(r"^macro-execution engine=\w+ (.*)$", log, re.M)

    assert len(records(native)) == count and records(ref) == records(native), (ref, native)
    if error:
        def reports(log):
            return [line for line in log.splitlines() if ": error[" in line or ": note:" in line]

        assert reports(native) == reports(ref), (native, ref)
    return keys[0]


def scenario():
    original = compare("rfc", [142, 130], expected=20)
    main.write_text(source.replace("{7}", "{8}"))
    assert compare("eight", [142, 130], expected=21) == original
    main.write_text(source.replace("{7}", "{missing}"))
    compare("missing", [142, 148], error="main.gti:6:40: error[GTI-S2001]: Undefined name 'missing'")
    main.write_text(source.replace("{7}", "{local}"))
    repeated = invoke("duplicate", "aot", expected=26)
    assert repeated.count("macro-native ") == 2 and "macro-replay" not in repeated, repeated
    main.write_text(source.replace("{7}", "{7 + 6}"))
    compare("span", [142, 129], error="main.gti:6:40: error[GTI-S2124]: expected one token")
    main.write_text(source)
    library.write_text(producer.replace("- 4;", "- 3;"))
    assert compare("edit", [117, 117], error="bad arithmetic") != original
    library.write_text(producer.replace("value * 3", "value * 2147483647"))
    compare("overflow", [87, 87], error="library.gti:8:18: note: Evaluation stopped here.")
    library.write_text(producer)
    compare("last", [142, 130], "--constexpr-steps", "168", "--constexpr-depth", "2",
            "--syntax-nodes", "5")
    compare("steps", [142, 130], "--constexpr-steps", "167", error="execution-step limit")
    compare("depth", [14, 14], "--constexpr-depth", "1", error="call depth exceeded")
    compare("nodes", [130, 122], "--syntax-nodes", "4", error="syntax-nodes limit")
    library.write_text(producer.replace("size(input)", "size(std::syntax::group(input,0u64))"))
    compare("group", [157, 141], expected=20)

    # A helper can have no language failure edge and still need the
    # correct request pointer for its service calls and budget checks.
    helper = "constexpr std::syntax::expr take(std::syntax::tokens t) { " \
             "return std::syntax::parse(std::syntax::slice(t,1u64,2u64)); }\n"
    library.write_text(producer.replace("export #macro(proc)", helper + "export #macro(proc)").replace(
        "std::syntax::parse(std::syntax::slice(input, 1u64, 2u64))", "take(input)"))
    compare("syntax-helper", [149, 137], expected=20)
    main.write_text('import "library.gti";\nint main(){int local=8;return choose! { local };}\n')
    library.write_text("""export module library;
import std.syntax;
export #macro(proc) std::syntax::expr choose(std::syntax::source t) {
    return std::syntax::parse(std::syntax::lex(t, 1u64, 6u64));
}
""")
    compare("source", [43], expected=8, grammar="source")

    main.write_text('import "library.gti"; int main(){int x=8;return take!({x * 3});}')
    other = """export module library;
import std.syntax;
constexpr int adjust(int x) { return x / (x - 1); }
export #macro(proc) std::syntax::expr take(std::syntax::tokens t) {
    if (adjust(3) == 1) return std::syntax::parse(std::syntax::slice(t, 1u64, 4u64));
    return std::syntax::fail(std::syntax::location(t, 1u64, 2u64), "predicate failed");
}
"""
    library.write_text(other)
    compare("expression", [60], expected=24)
    library.write_text(other.replace("adjust(3)", "adjust(1)"))
    compare("division", [12], error="library.gti:3:40: note: Evaluation stopped here.")

    # The last step enters a terminal intrinsic through two track_caller wrappers.
    # A refused dispatch stops inside the innermost frame before propagation.
    main.write_text('import "library.gti";\nint main() { return halt!{0}; }\n')
    library.write_text("""export module library;
import std.panic;
import std.syntax;
export #macro(proc) std::syntax::expr halt(std::syntax::tokens input) {
  if (std::syntax::size(input) > 0u64)
    std::panic("");
  return std::syntax::parse(input);
}
""")
    compare("before-panic", [18], "--constexpr-steps", "24", error="execution-step limit")
    compare("panic", [18], "--constexpr-steps", "25", error='Compile-time evaluation panicked: ""')

    main.write_text(source.replace("{local}", "{local + 1}"))
    # Enter the long helper only on the first invocation. The second must
    # still succeed in the same analysis, with its own account and arena.
    library.write_text(producer.replace(
        "    if (shift(3)", "    mut int rounds = 3;\n"
        "    if (std::syntax::size(input) != 3u64) rounds = 100000000;\n"
        "    if (shift(rounds)"))
    invoke("kill", "aot", "--constexpr-steps", "4000000000",
           error="The native macro engine could not run procedural macro 'choose': "
                 "procedural worker killed by signal 9 (SIGKILL)",
           interrupt=True)
    main.write_text(source)
    library.write_text(producer)
    compare("recovery", [142, 130], expected=20)


try:
    # Resident libraries off here, on in verified_macro_unit_resident.
    for RESIDENT in (os.environ.get("GTI_TEST_RESIDENT", "off"),):
        assert RESIDENT in ("off", "on"), RESIDENT
        main.write_text(source)
        library.write_text(producer)
        scenario()
finally:
    main.write_text(source)
    library.write_text(producer)
