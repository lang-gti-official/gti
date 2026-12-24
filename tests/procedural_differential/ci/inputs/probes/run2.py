"""Single-construct probes: python3 run2.py GTI [names].

*.helper defines `constexpr int helper()`; the macro returns its value as a
literal and the program prints it and the run-time value. *.tok defines
`constexpr std::syntax::expr build(std::syntax::tokens input)`; the macro
returns it and the program prints the expansion (or the build fails with
its diagnostic). Each probe runs under the interpreter and twice under
native. SAME needs equal traces, equal diagnostics, equal output, both
native runs identical, and (for .helper) the macro value equal to the
run-time value."""
import os, re, subprocess, sys
from pathlib import Path
gti = sys.argv[1]; only = sys.argv[2:]
HEAD = ("export module library;\nimport std.syntax;\nimport std.memory;\n"
        "import std.string;\nimport std.string_view;\nimport std.vector;\nimport std.array;\nimport std.algorithm;\nimport std.numeric;\nimport std.utility;\n"
        "constexpr std::string digits(int v) {\n  mut std::string s{};\n  mut int n = v;\n"
        "  if (n < 0) { n = 0 - n; s.push_back('-'); }\n  mut std::string r{};\n"
        "  std::string_view table = \"0123456789\";\n  if (n == 0) { r.push_back('0'); }\n"
        "  while (n > 0) { r.push_back(table[uint64_t(n % 10)]); n = n / 10; }\n"
        "  mut int i = int(r.size()) - 1;\n  while (i >= 0) { s.push_back(r[uint64_t(i)]); i = i - 1; }\n"
        "  return s;\n}\n")
MACRO_H = ("export int run_helper() { return helper(); }\n"
           "export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {\n"
           "  return std::syntax::parse(std::syntax::literal(digits(helper()).view(), "
           "std::syntax::location(input, 0u64, 1u64)));\n}\n")
MAIN_H = ('import "library.gti";\nimport std.io;\n'
          'int main() {\n  std::println(choose!({}));\n  std::println(run_helper());\n  return 0;\n}\n')
MACRO_T = ("export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {\n"
           "  return build(input);\n}\n")
MAIN_T = ('import "library.gti";\nimport std.io;\n'
          'int main() {\n  std::println(choose!({ARGS}));\n  return 0;\n}\n')
EX = re.compile(r"macro-execution engine=\w+ steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)")

host_n = 0
again_n = 0
HOSTLINE = re.compile(r'^macro-host-unavailable ', re.M)
# PD_CRITERION=1 (PROFILE=native, owner decision 2026-12-20): failure kinds,
# not steps or positions; at a ResourceLimit the stop note is not compared;
# native completing where the interpreter failed with 1 or 2 is IMPROVED.
CRITERION = os.environ.get('PD_CRITERION') == '1'
# PD_EXCUSED (criterion.py EXCUSED as JSON, set by decision.sh): the closed
# list of ruled interpreter failures. Native completing over exactly that
# failure, with the program (its macro value and its run-time value, the
# ordinary compiled computation) built, run, returning 0 and equal, is
# EXCUSED; anything else stays DIFF.
import json
EXCUSED = json.loads(os.environ.get('PD_EXCUSED') or '{}') if CRITERION else {}
def crit(r):
    lim = any(m[1] == '4' for m in r[1])
    return ([m[1] for m in r[1]], [l for l in r[2] if not (lim and 'Evaluation stopped here' in l)], r[3])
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
same_n = 0
for f in sorted(list(Path('.').glob('*.helper')) + list(Path('.').glob('*.tok'))):
    if only and f.stem not in only: continue
    d = Path('cases') / f.stem; d.mkdir(parents=True, exist_ok=True)
    text = f.read_text()
    tok = f.suffix == '.tok'
    args = ''
    if tok:
        m = re.search(r'^// args: (.*)$', text, re.M)
        args = m.group(1) if m else '1 + 2'
    (d / 'library.gti').write_text(HEAD + text + (MACRO_T if tok else MACRO_H))
    (d / 'main.gti').write_text((MAIN_T.replace('ARGS', args)) if tok else MAIN_H)
    row, checks, prc = [], [], []
    for e in ('interpreter', 'aot', 'aot'):
        env = dict(os.environ, GTI_MACRO_ENGINE=e, GTI_MACRO_DISABLE_REPLAY='1', GTI_TRACE_MACRO_UNITS='1')
        exe = f'prog-{e}{len(row)}'
        cmd = [gti, '--progress=never', '--color=never', 'main.gti', '-o', exe]
        p = subprocess.run(cmd, cwd=d, env=env, capture_output=True, text=True, timeout=600)
        again = False
        if HOSTLINE.search(p.stderr):
            # Verifier V44: the same compile once more alone (this runner
            # runs one at a time); host-unavailable again is a fault.
            try:
                again = bool(HOSTLINE.search(subprocess.run(
                    cmd, cwd=d, env=env, capture_output=True, text=True, timeout=600).stderr))
            except subprocess.TimeoutExpired:
                again = True
            again_n += again
        ms = [x.groups() for x in EX.finditer(p.stderr)]
        diag = [re.sub(r'^.*?/cases/[^/]+/', '', l) for l in p.stderr.splitlines()
                if ('error[' in l or 'note:' in l) and 'macro-execution' not in l]
        out = None
        prc.append(None)
        if p.returncode == 0:
            try:
                q = subprocess.run([str(d / exe)], capture_output=True, text=True, timeout=60)
                out, prc[-1] = q.stdout.split(), q.returncode
            except subprocess.TimeoutExpired:
                out, prc[-1] = None, 'timeout'
        row.append((e, ms, diag, out))
        checks.append(f'{e} {engine_check(p.stderr, e)}')
        if again:
            checks[-1] = f'{e} FAULT (native did not finish: host unavailable again when rerun alone)'
    i, a, a2 = row
    # Verifier V40: a run with no execution record is never SAME.
    same = i[1:] == a[1:] and a[1:] == a2[1:] and all(r[1] for r in row)
    nondet = a[1:] != a2[1:]
    if not tok and i[3] is not None and (len(i[3]) != 2 or i[3][0] != i[3][1]):
        same = False
    better = False
    if CRITERION:
        ci, ca, ca2 = crit(i), crit(a), crit(a2)
        nondet = ca != ca2
        same = ci == ca and not nondet and all(r[1] for r in row)
        better = (not same and not nondet and all(r[1] for r in row) and prc[1:] == [0, 0]
                  and all(k in ('1', '2') for k in ci[0]) and set(ca[0]) == {'0'}
                  and len(ci[0]) == len(ca[0]))
        out = a[3]
        if (same or better) and not tok and out is not None and (len(out) != 2 or out[0] != out[1]):
            same = better = False
    if not tok and i[3] is not None and (len(i[3]) != 2 or i[3][0] != i[3][1]):
        same = better = False
    excused = False
    if CRITERION and not same and not nondet and f.stem in EXCUSED and not tok:
        e = EXCUSED[f.stem]
        want = (str(e['failure']), str(e['function']), str(e['block']), str(e['instruction']))
        errs = [l for l in i[2] if 'error[' in l]
        excused = (len(i[1]) == 1 and tuple(i[1][0][1:5]) == want
                   and bool(errs) and errs[0].endswith('error[GTI-S2124]: ' + e['message'])
                   and all(len(r[1]) == 1 and r[1][0][1] == '0' for r in (a, a2))
                   and prc[1:] == [0, 0]
                   and a[3] is not None and len(a[3]) == 2 and a[3][0] == a[3][1] and a[3] == a2[3])
        better = False
    tag = 'SAME' if same else ('EXCUSED' if excused else ('IMPROVED' if better else ('NONDET' if nondet else 'DIFF')))
    if any(' NOT RUN' in c for c in checks):
        tag, same = 'NOTRUN', False  # never evidence (verifier V39)
    if any(' FAULT' in c for c in checks):
        tag, same = 'FAULT', False  # verifier V44
    if tag in ('IMPROVED', 'EXCUSED'):
        same = True
    same_n += same
    print(f'{tag} {f.stem}')
    print('    engines: ' + '; '.join(checks))
    if not same or tag in ('IMPROVED', 'EXCUSED') or '-v' in os.environ.get('PROBE', ''):
        for r in row: print('   ', r[0], r[1][:2], r[2][:2], 'out=' + str(r[3]))
    else:
        print('   ', i[1][:1], 'out=' + str(i[3]))
print(same_n, 'SAME')
print(f'host-unavailable runs: {host_n}; native did not finish (host unavailable again when rerun alone): {again_n}')
