#!/usr/bin/env python3
"""v90_size: large types in a macro's helper. A payload enum with an int[S] variant, used N times (or to depth N) in four
placements: own (make_unique of a holder, one at a time), local (a binding per loop round), deep (a binding per frame of a
recursion N deep), vec (N push_back into one vector). Both engines, default budget, storage off, 150 s limit per run.
usage: v90_size.py GTI OUT [case...]    One JSON row per case; last line TOTAL.
kinds: ok / failK (both alike) / differ / crash (an exit other than 0 or 65, or a signal named in the output) / timeout."""
import os, re, subprocess, sys, json, time, signal
from pathlib import Path
assert not [k for k in os.environ if k.startswith("GTI_NATIVE_MACRO")]
gti, out, only = sys.argv[1], Path(sys.argv[2]), set(sys.argv[3:])
def lib(size, count, place):
    body = {"own": f"for (mut int i = 0; i < {count}; i++) {{ std::unique_ptr<Holder> p = std::make_unique<Holder>(Tok::Num(1)); total = total + tag(p->t); }}",
            "local": f"for (mut int i = 0; i < {count}; i++) {{ mut Tok t = Tok::Num(1); total = total + tag(t); }}",
            "deep": f"total = deep({count} - 1);",
            "vec": f"mut std::vector<Tok> v{{}}; for (mut int i = 0; i < {count}; i++) {{ v.push_back(Tok::Num(1)); }} for (mut int i = 0; i < {count}; i++) {{ total = total + tag(v[uint64_t(i)]); }}"}[place]
    return f'''export module library;
import std.syntax;
import std.memory;
import std.utility;
import std.vector;
enum class Tok {{ End, Big(int[{size}] a), Num(int n) }};
class Holder {{ public: mut Tok t; constexpr Holder(Tok a) : t(std::move(a)) {{}} }};
constexpr int tag(Tok& t) {{ switch (t) {{ case Tok::End: return 1; case Tok::Big: return 2; case Tok::Num(n): return n; }} }}
constexpr int deep(int d) {{ mut Tok t = Tok::Num(1); if (d == 0) return tag(t); return deep(d - 1) + tag(t); }}
constexpr int helper() {{
  mut int total = 0;
  {body}
  return total;
}}
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {{
  if (helper() == {count}) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong");
}}
'''
CASES = {}
for place in ("own", "local", "deep", "vec"):
    for size in (8, 1000, 8000, 8400, 100000, 1000000):
        for count in (1, 10, 1000):
            if size >= 100000 and count > 10: continue
            if place == "deep" and count > 10 and size > 1000: continue
            CASES[f"{place}_s{size}_n{count}"] = (size, count, place)
TR = r"macro-execution engine=%s steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)"
tot = {}
for name, (size, count, place) in CASES.items():
    if only and name not in only: continue
    d = out / name; d.mkdir(parents=True, exist_ok=True)
    (d / "library.gti").write_text(lib(size, count, place))
    (d / "main.gti").write_text('import "library.gti";\nint main() { return choose!({42}); }\n')
    row = {"case": name}
    for engine in ("interpreter", "aot"):
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_CACHE="1")
        env.pop("GTI_MACRO_CACHE_NAMESPACE", None)
        t0 = time.monotonic()
        p = subprocess.Popen([gti, "main.gti", "--emit-mir", "-o", os.devnull], cwd=d, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, start_new_session=True)
        try:
            err = p.communicate(timeout=150)[1]; rc = p.returncode
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL); err = p.communicate()[1]; rc = "timeout"
        row[engine] = {"exit": rc, "seconds": round(time.monotonic() - t0, 1), "trace": re.findall(TR % engine, err),
                       "diag": [re.sub(r"^\S*/", "", r) for r in err.splitlines() if ": error" in r or ": note:" in r or "internal compiler" in r.lower()],
                       "signal": sorted(set(re.findall(r"SIG[A-Z]+", err)))}
    i, n = row["interpreter"], row["aot"]
    same = (i["exit"], i["trace"], i["diag"]) == (n["exit"], n["trace"], n["diag"])
    kind = ("timeout" if "timeout" in (i["exit"], n["exit"]) else "crash" if any(e["exit"] not in (0, 65) or e["signal"] for e in (i, n)) else
            "differ" if not same else "rejected" if not i["trace"] else "ok" if i["exit"] == 0 else "fail" + i["trace"][0][1])
    row["kind"] = kind; tot[kind] = tot.get(kind, 0) + 1
    print(json.dumps(row), flush=True)
print("TOTAL", json.dumps(tot, sort_keys=True))
