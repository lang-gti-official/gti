"""Run each repro helper under both engines: python3 run.py GTI [names].

v2: the macro returns the helper's value (it no longer fails with "wrong"
when the value is not 42), and each engine also builds the program, which
prints the macro's compile-time value and the helper's run-time value. A
repro is SAME only if the traces agree and, when both complete, both
engines' macro values equal the run-time value."""
import os, re, subprocess, sys
from pathlib import Path
gti = sys.argv[1]; only = sys.argv[2:]
# PD_CRITERION=1 (PROFILE=native, owner decision 2026-12-20): the failure
# kind, not the step count or position; native completing where the
# interpreter failed with 1 or 2 is IMPROVED (its values still checked).
CRITERION = os.environ.get('PD_CRITERION') == '1'
HEAD = ("export module library;\nimport std.syntax;\nimport std.memory;\n"
        "import std.string;\nimport std.vector;\n"
        "constexpr std::string digits(int v) {\n  mut std::string s{};\n  mut int n = v;\n"
        "  if (n < 0) { n = 0 - n; s.push_back('-'); }\n  mut std::string r{};\n"
        "  std::string_view table = \"0123456789\";\n  if (n == 0) { r.push_back('0'); }\n"
        "  while (n > 0) { r.push_back(table[uint64_t(n % 10)]); n = n / 10; }\n"
        "  mut int i = int(r.size()) - 1;\n  while (i >= 0) { s.push_back(r[uint64_t(i)]); i = i - 1; }\n"
        "  return s;\n}\n")
MACRO = ("export int run_helper() { return helper(); }\n"
         "export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {\n"
         "  return std::syntax::parse(std::syntax::literal(digits(helper()).view(), "
         "std::syntax::location(input, 0u64, 1u64)));\n}\n")
MAIN = ('import "library.gti";\nimport std.io;\n'
        'int main() {\n  std::println(choose!({}));\n  std::println(run_helper());\n  return 0;\n}\n')
EX = re.compile(r"macro-execution engine=\w+ steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)")

host_n = 0
again_n = 0
HOSTLINE = re.compile(r'^macro-host-unavailable ', re.M)
def engine_check(err, e):
    """Whether this run's records are a run of engine E (verifier V33,
    V37, V39): the request and execution records name E, an aot run holds
    no interpreter run, and every aot execution that took a step has a
    worker for its request. 'none' when the run made no request. A native
    request the host could not run (macro-host-unavailable, A's 864d3ad0e)
    ran nothing."""
    global host_n
    if hu := len(re.findall(r"^macro-host-unavailable ", err, re.M)):
        host_n += 1  # runs, not records
        return f'NOT RUN ({hu} native macro host unavailable)'
    total = len(re.findall(r"^macro-request ", err, re.M))
    reqs = re.findall(r"^macro-request request=(\d+) .*?\bengine=(\w+)", err, re.M)
    execs = re.findall(r"^macro-execution engine=(\w+) ", err, re.M)
    if not total and not execs:
        return 'none'
    if len(reqs) != total or len(execs) != len(re.findall(r"^macro-execution ", err, re.M)):
        return 'NOT RUN (a record names no engine)'
    named = sorted({x for _, x in reqs} | set(execs))
    if named != [e]:
        return f'NOT RUN (records name engines {named}, not {e})'
    if e != 'interpreter' and re.search(r"^macro-run ", err, re.M):
        return f'NOT RUN (interpreter run under {e})'
    if e == 'aot':
        workers, cur = set(re.findall(r"^macro-worker request=(\d+) ", err, re.M)), None
        for line in err.splitlines():
            if m := re.match(r"macro-request request=(\d+) ", line):
                cur = m.group(1)
            elif m := re.match(r"macro-execution engine=aot steps=(\d+) ", line):
                if int(m.group(1)) > 0 and cur not in workers:
                    return 'NOT RUN (aot run with steps and no macro-worker record)'
                cur = None
    return 'ok'
for f in sorted(Path('.').glob('*.helper')):
    if only and f.stem not in only: continue
    d = Path('cases') / f.stem; d.mkdir(parents=True, exist_ok=True)
    (d / 'library.gti').write_text(HEAD + f.read_text() + MACRO)
    (d / 'main.gti').write_text(MAIN)
    row, checks, prc = [], [], []
    for e in ('interpreter', 'aot'):
        env = dict(os.environ, GTI_MACRO_ENGINE=e, GTI_MACRO_DISABLE_REPLAY='1', GTI_TRACE_MACRO_UNITS='1')
        exe = f'prog-{e}'
        cmd = [gti, '--progress=never', '--color=never', 'main.gti', '-o', exe]
        p = subprocess.run(cmd, cwd=d, env=env, capture_output=True, text=True, timeout=300)
        again = False
        if HOSTLINE.search(p.stderr):
            # Verifier V44: the same compile once more alone (this runner
            # runs one at a time); host-unavailable again is a fault.
            try:
                again = bool(HOSTLINE.search(subprocess.run(
                    cmd, cwd=d, env=env, capture_output=True, text=True, timeout=300).stderr))
            except subprocess.TimeoutExpired:
                again = True
            again_n += again
        m = EX.search(p.stderr)
        diag = [l.split('error')[-1][:110] for l in p.stderr.splitlines() if 'error[' in l or 'procedural worker for' in l]
        vals = None
        prc.append(None)
        if p.returncode == 0:
            q = subprocess.run([str(d / exe)], capture_output=True, text=True, timeout=60)
            vals, prc[-1] = q.stdout.split(), q.returncode
        row.append((e, m.groups() if m else None, diag[:1], vals))
        checks.append(f'{e} {engine_check(p.stderr, e)}')
        if again:
            checks[-1] = f'{e} FAULT (native did not finish: host unavailable again when rerun alone)'
    # Verifier V40: a run with no execution record is never SAME.
    same = row[0][1:3] == row[1][1:3] and all(r[1] is not None for r in row)
    for _, _, _, vals in row:
        if vals is not None and (len(vals) != 2 or vals[0] != vals[1]):
            same = False
    if (row[0][3] is None) != (row[1][3] is None):
        same = False
    better = False
    if CRITERION and all(r[1] is not None for r in row):
        same = row[0][1][1] == row[1][1][1] and row[0][2] == row[1][2]
        better = row[0][1][1] in ('1', '2') and row[1][1][1] == '0'
        for _, _, _, vals in row:
            if vals is not None and (len(vals) != 2 or vals[0] != vals[1]):
                same = better = False
        if better and (row[1][3] is None or prc[1] != 0):
            better = False
        if same and (row[0][3] is None) != (row[1][3] is None):
            same = False
    tag = 'SAME' if same else ('IMPROVED' if better else 'DIFF')
    if any(' NOT RUN' in c for c in checks):
        tag = 'NOTRUN'  # never evidence (verifier V39)
    if any(' FAULT' in c for c in checks):
        tag = 'FAULT'  # verifier V44
    print(f'{tag} {f.stem}')
    print('    engines: ' + '; '.join(checks))
    for r in row: print('   ', r[0], r[1], r[2], 'values(macro,run)=' + str(r[3]))
print(f'host-unavailable runs: {host_n}; native did not finish (host unavailable again when rerun alone): {again_n}')
