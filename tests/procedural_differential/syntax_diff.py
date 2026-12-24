#!/usr/bin/env python3
"""Differential cases for procedural macros that build token streams.

Each case is a macro `m_N(std::syntax::tokens input)` that builds an
expression from one kind of token builder, composed one of several ways,
with its tokens' origin at the input's first token, last token or whole
range; the expansion either evaluates (the program prints it) or carries
a type error or a `fail`/`fail_related` located at that origin. The
program is built with the interpreter and twice with native. A case
matches only if all three agree on the macro's trace tuple, the program's
output, and every diagnostic line (message, location and notes). A native
tuple that differs between its two runs is native-nondeterministic.
Expansions are compared by their behaviour and diagnostics: a token's
spelling, kind, origin and binding identity each change one of them.
Step-limit points: for a sample, each engine reruns the case alone at the
step total minus one, the total, and plus one.

    syntax_diff.py --gti GTI --out DIR [--jobs N] [--steps-sample K]
"""
from __future__ import annotations
import argparse, concurrent.futures, itertools, json, os, random, re
import subprocess
from pathlib import Path

import lifetimes as L  # the limit-run ledger (verifier V38)
import criterion as K  # noqa: E402

CRITERION = False

BUILDERS = ["literal", "identifier", "keyword", "punctuation",
            "string_literal", "slice_input", "splice", "fresh_reference"]
COMPOSE = ["single", "join_left", "join_right", "via_vector", "via_struct",
           "recursion"]
ORIGIN = ["first", "last", "whole"]
OUTCOME = ["value", "type_error"]
FAILS = ["fail", "fail_related"]
ARGS = "40 + 2"

EXEC = re.compile(r"macro-execution engine=(\w+) steps=(\d+) failure=(\d+) "
                  r"function=(\d+) block=(\d+) instruction=(\d+)")
REQ = re.compile(r"macro-request request=(\d+) .*?name=(m_\d+)")

HEAD = """export module library;
import std.syntax;
import std.string;
import std.string_view;
import std.vector;
// identifier("k_") names this; reference(fresh("k_")) must not.
constexpr int k_ = 7;
struct Part { std::syntax::tokens t; std::syntax::span s;
  constexpr Part(std::syntax::tokens a, std::syntax::span b) : t(a), s(b) {} };
constexpr std::syntax::tokens P(std::string_view s, std::syntax::span at) {
  return std::syntax::punctuation(s, at); }
constexpr std::syntax::tokens J(std::syntax::tokens a, std::syntax::tokens b) {
  return std::syntax::join(a, b); }
constexpr std::syntax::tokens paren(std::syntax::tokens a, std::syntax::span at) {
  return J(P("(", at), J(a, P(")", at))); }
constexpr std::syntax::tokens wrap(std::syntax::tokens a, std::syntax::span at, int d) {
  if (d == 0) return a;
  return paren(wrap(a, at, d - 1), at); }
"""


def cases():
    out = []
    for b, c, o, x in itertools.product(BUILDERS, COMPOSE, ORIGIN, OUTCOME):
        out.append((b, c, o, x))
    for f, c, o in itertools.product(FAILS, COMPOSE, ORIGIN):
        out.append(("literal", c, o, f))
    return out


def key(c):
    return "/".join(c) + "/syntax"


def render(c, n):
    b, comp, origin, outcome = c
    at = {"first": "std::syntax::location(input, 1u64, 2u64)",
          "last": "std::syntax::location(input, n - 2u64, n - 1u64)",
          "whole": "std::syntax::location(input, 0u64, n)"}[origin]
    base = {
        "literal": "std::syntax::literal(\"7\", at)",
        "identifier": "std::syntax::identifier(\"k_\", at)",
        "keyword": "paren(J(std::syntax::keyword(\"true\", at), J(P(\"?\", at), "
                   "J(std::syntax::literal(\"7\", at), J(P(\":\", at), "
                   "std::syntax::literal(\"8\", at))))), at)",
        "punctuation": "J(P(\"-\", at), paren(J(P(\"-\", at), "
                       "std::syntax::literal(\"7\", at)), at))",
        "string_literal": "std::syntax::string_literal(\"se\\\"ven\", at)",
        "slice_input": "std::syntax::slice(input, 1u64, n - 1u64)",
        "splice": "std::syntax::splice(std::syntax::parse("
                  "std::syntax::slice(input, 1u64, n - 1u64)))",
        "fresh_reference": "std::syntax::reference(std::syntax::fresh("
                           "\"k_\", at))",
    }[b]
    lines = ["uint64_t n = std::syntax::size(input);", f"auto at = {at};",
             f"auto t0 = {base};"]
    zero = "std::syntax::literal(\"0\", at)"
    if comp == "single":
        lines.append("auto t = t0;")
    elif comp == "join_left":
        lines.append(f"auto t = J(J(paren(t0, at), P(\"+\", at)), {zero});"
                     if b != "string_literal" else "auto t = paren(t0, at);")
    elif comp == "join_right":
        lines.append(f"auto t = J({zero}, J(P(\"+\", at), paren(t0, at)));"
                     if b != "string_literal" else
                     "auto t = J(P(\"(\", at), J(t0, P(\")\", at)));")
    elif comp == "via_vector":
        # A vector cannot hold tokens directly; a record holding them can.
        lines += ["mut std::vector<Part> v{};",
                  "v.push_back(Part(P(\"(\", at), at));",
                  "v.push_back(Part(t0, at));",
                  "v.push_back(Part(P(\")\", at), at));",
                  "mut auto t = v[0].t;",
                  "for (mut uint64_t i = 1u64; i < v.size(); i++) "
                  "{ t = J(t, v[i].t); }"]
    elif comp == "via_struct":
        lines += ["Part a_ = Part(t0, at);",
                  "Part b_ = Part(a_.t, std::syntax::location(input, 0u64, 1u64));",
                  "auto t = paren(a_.t, b_.s);"]
    else:
        lines.append("auto t = wrap(t0, at, 3);")
    if outcome == "value":
        lines.append("return std::syntax::parse(t);")
    elif outcome == "type_error":
        lines.append("return std::syntax::parse(J(t, J(P(\"*\", at), "
                     "std::syntax::string_literal(\"x\", at))));")
    elif outcome == "fail":
        lines.append("return std::syntax::fail(at, \"Unsupported "
                     "variant 'x'\");")
    else:
        lines.append("return std::syntax::fail_related(at, \"Conflicting "
                     "utility\", std::syntax::location(input, 0u64, 1u64));")
    body = "\n  ".join(lines)
    return (f"constexpr std::syntax::expr b_{n}(std::syntax::tokens input) {{\n"
            f"  {body}\n}}\n"
            f"export #macro(proc) std::syntax::expr m_{n}("
            f"std::syntax::tokens input) {{ return b_{n}(input); }}\n")


def build(gti, d, engine, steps=None):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1")
    cmd = [str(gti), "--progress=never", "--color=never", "main.gti",
           "-o", f"prog-{engine}"]
    if steps is not None:
        if steps < 1:
            raise ValueError(f"--constexpr-steps {steps} is not a limit")
        cmd += ["--constexpr-steps", str(steps)]
    p, again = L.H.run(cmd, cwd=d, env=env, timeout=900,
                       label=f"{d} {engine} steps={steps}")
    tr, cur, rid, workers, host = {}, None, None, set(), set()
    for line in p.stderr.splitlines():
        if m := re.match(r"macro-worker request=(\d+) ", line):
            workers.add(m.group(1))
        elif line.startswith("macro-host-unavailable ") and cur:
            # A's 864d3ad0e: the native host could not run the request.
            tr[cur] = None
            host.add(cur)
            cur = None
        elif m := REQ.search(line):
            cur, rid = m.group(2), m.group(1)
            # Verifier V33: a request another engine served is not run.
            if (e := re.search(r"\bengine=(\w+)", line)) is None or e.group(1) != engine:
                tr[cur] = None
                cur = None
        elif line.startswith("macro-run ") and cur and engine != "interpreter":
            tr[cur] = None
            cur = None
        elif (m := EXEC.search(line)) and cur:
            tr[cur] = (tuple(int(x) for x in m.groups()[1:])
                       if m.group(1) == engine else None)
            # Verifier V37: a native run that took a step had a worker.
            if engine == "aot" and tr[cur] and tr[cur][0] > 0 and rid not in workers:
                tr[cur] = None
            cur = None
    diag = [re.sub(r"^.*/(main|library)\.gti", r"\1.gti", l)
            for l in p.stderr.splitlines()
            if ("error[" in l or "note:" in l or "warning[" in l)
            and "macro-" not in l]
    out = None
    if p.returncode == 0:
        q = subprocess.run([str(d / f"prog-{engine}")], capture_output=True,
                           text=True, timeout=60)
        out = q.stdout.splitlines()
    # Verifier V44: names host-unavailable again when rerun alone.
    return tr, diag, out, host, (host if again else set())


def write(d, items):
    d.mkdir(parents=True, exist_ok=True)
    (d / "library.gti").write_text(HEAD + "".join(render(c, n)
                                                  for n, c in items))
    calls = "".join(f"  std::println(m_{n}!({{{ARGS}}}));\n" for n, _ in items)
    (d / "main.gti").write_text('import "library.gti";\nimport std.io;\n'
                                "int main() {\n  int k_ = 7;\n" + calls +
                                "  return k_ - 7;\n}\n")


def run_group(gti, d, items):
    write(d, items)
    i = build(gti, d, "interpreter")
    a = build(gti, d, "aot")
    a2 = build(gti, d, "aot")
    res = {}
    for n, c in items:
        m = f"m_{n}"
        ti, ta, ta2 = i[0].get(m), a[0].get(m), a2[0].get(m)
        cls = "match"
        if any(m in x[4] for x in (i, a, a2)):
            cls = "native-did-not-finish"
        elif any(m in x[3] for x in (i, a, a2)):
            cls = "host-unavailable"
        elif ti is None:
            cls = "no-request"  # the compiler ran nothing for this case
        elif ta is None or ta2 is None:
            # No aot record for it: nothing ran, or another engine did.
            cls = "native-not-run"
        elif ta != ta2:
            cls = "native-nondeterministic"
        elif CRITERION and (e := K.engines(ti, ta)) != "equal":
            # PROFILE=native (owner decision 2026-12-20): failure kinds only.
            # G4: no ordinary program to check the value: it blocks.
            cls = "improvement-unchecked" if e == "improvement" else f"native-{e}"
        elif not CRITERION and ti != ta:
            cls = "native-trace-diff"
        res[key(c)] = {"class": cls, "interpreter": ti, "native": ta,
                       "native_repeat": ta2}
    # Group-wide comparisons: output and diagnostics.
    same_out = i[1:3] == a[1:3]
    if CRITERION and not same_out and any(K.limited(t) for t in i[0].values() if t):
        # A limit's stop position is not compared.
        same_out = (K.without_stop(i[1]), i[2]) == (K.without_stop(a[1]), a[2])
    if a[1:3] != a2[1:3]:
        for n, c in items:
            if res[key(c)]["class"] not in ("host-unavailable", "native-did-not-finish"):
                res[key(c)]["class"] = "native-nondeterministic"
    elif not same_out:
        for n, c in items:
            if res[key(c)]["class"] == "match":
                res[key(c)]["class"] = "native-output-diff"
    for n, c in items:
        res[key(c)]["diag"] = i[1][:6]
        res[key(c)]["output"] = i[2]
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gti", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--batch", type=int, default=24)
    ap.add_argument("--steps-sample", type=int, default=12)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--criterion", action="store_true",
                    help="PROFILE=native: full budget only, compared by criterion.py")
    a = ap.parse_args()
    global CRITERION
    CRITERION = a.criterion
    if CRITERION:
        a.steps_sample = 0   # budget limits are the native gate's limits part
    gti = a.gti.resolve()
    allc = list(enumerate(cases()))
    # A case whose expansion is rejected builds alone: an error would
    # stop the rest of a shared program from producing output.
    alone = lambda c: c[3] != "value" or c[0] == "fresh_reference"
    ok = [x for x in allc if not alone(x[1])]
    bad = [x for x in allc if alone(x[1])]
    groups = [ok[k:k + a.batch] for k in range(0, len(ok), a.batch)]
    groups += [[x] for x in bad]   # an error stops later expansions
    results = {}
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for r in pool.map(lambda g: run_group(gti, a.out / f"g{g[0]:03d}",
                                              g[1]), enumerate(groups)):
            results.update(r)
    # Step-limit points around each sampled case's total.
    rng = random.Random(a.seed)
    sample = rng.sample([x for x in ok if results[key(x[1])]["interpreter"]],
                        min(a.steps_sample, len(ok)))

    def limits(x):
        n, c = x
        d0 = a.out / "steps" / f"c{n}"
        write(d0, [x])
        total = build(gti, d0, "interpreter")[0][f"m_{n}"][0]
        rows = {}
        for s in (total - 1, total, total + 1):
            d = a.out / "steps" / f"c{n}_{s}"
            write(d, [x])
            rows[s] = [build(gti, d, e, s)[0].get(f"m_{n}")
                       for e in ("interpreter", "aot", "aot")]
            for e, v in zip(("interpreter", "aot", "aot"), rows[s]):
                L.count_limit_run("syntax_diff", e, v is not None)
        return key(c), rows
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for k, rows in pool.map(limits, sample):
            results[k]["step_limits"] = {str(s): v for s, v in rows.items()}
            if any(None in v for v in rows.values()):
                # Verifier V33: runs with no execution trace (nothing ran,
                # or the limit fell before the request) are not equal.
                results[k]["class"] = "step-limit-not-run"
            elif any(v[0] != v[1] or v[1] != v[2] for v in rows.values()):
                results[k]["class"] = "step-limit-diff"
    classes = {}
    for r in results.values():
        classes[r["class"]] = classes.get(r["class"], 0) + 1
    (a.out / "summary.json").write_text(json.dumps(
        {"classes": classes, "results": results,
         "host_unavailable": len(L.HOST_SEEN),
         "native_did_not_finish": len(L.HOST_AGAIN)}, indent=1))
    print("classes:", classes)
    print(L.H.counts())
    ok = {"match", "improvement"} if CRITERION else {"match"}
    return 0 if classes and set(classes) <= ok and not L.HOST_SEEN else 1


if __name__ == "__main__":
    raise SystemExit(main())
