#!/usr/bin/env python3
"""v91_frame: one body with K locals of a payload enum with an int[S] variant (each value below 8 MiB), called to depth D.
The frame of one call is about K*4*S bytes. Looks at frames larger than the slack of the native stack and at frames that
pass the frame limit in one call. Both engines, default budget, storage and replay off, 300 s limit per run.
usage: v91_frame.py GTI OUT [case...]   kinds as in v90_size.py, plus 'limit' (interpreter completes, native reports a
native limit in its diagnostic and exits 65 with no signal)."""
import os, re, subprocess, sys, json, time, signal
from pathlib import Path
assert not [k for k in os.environ if k.startswith("GTI_NATIVE_MACRO")]
gti, out, only = sys.argv[1], Path(sys.argv[2]), set(sys.argv[3:])
def lib(size, k, depth):
    decl = " ".join(f"mut Tok t{i} = Tok::Num(1);" for i in range(k))
    use = " + ".join(f"tag(t{i})" for i in range(k))
    return f'''export module library;
import std.syntax;
enum class Tok {{ End, Big(int[{size}] a), Num(int n) }};
constexpr int tag(Tok& t) {{ switch (t) {{ case Tok::End: return 1; case Tok::Big: return 2; case Tok::Num(n): return n; }} }}
constexpr int deep(int d) {{ {decl} if (d == 0) return {use}; return deep(d - 1) + {use}; }}
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {{
  if (deep({depth} - 1) == {k * depth}) return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "wrong");
}}
'''
CASES = {f"k{k}_s{s}_d{d}": (s, k, d) for s, k, d in (
    (1000, 20, 3), (1000000, 4, 1), (1000000, 20, 1), (1000000, 20, 3), (1000000, 20, 12), (1000000, 20, 13), (1000000, 20, 14),
    (1000000, 100, 1), (1000000, 100, 2), (1000000, 100, 3), (1000000, 250, 1), (1000000, 270, 1), (1000000, 300, 1), (1000000, 600, 1),
    (2000000, 140, 1), (2000000, 300, 1))}
TR = r"macro-execution engine=%s steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)"
tot = {}
for name, (size, k, depth) in CASES.items():
    if only and name not in only: continue
    d = out / name; d.mkdir(parents=True, exist_ok=True)
    (d / "library.gti").write_text(lib(size, k, depth))
    (d / "main.gti").write_text('import "library.gti";\nint main() { return choose!({42}); }\n')
    row = {"case": name, "frame_mb": round(k * 4 * size / 2**20)}
    for engine in ("interpreter", "aot"):
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_CACHE="1")
        env.pop("GTI_MACRO_CACHE_NAMESPACE", None)
        t0 = time.monotonic()
        p = subprocess.Popen([gti, "main.gti", "--emit-mir", "-o", os.devnull], cwd=d, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, start_new_session=True)
        try:
            err = p.communicate(timeout=300)[1]; rc = p.returncode
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL); err = p.communicate()[1]; rc = "timeout"
        row[engine] = {"exit": rc, "seconds": round(time.monotonic() - t0, 1), "trace": re.findall(TR % engine, err),
                       "diag": [re.sub(r"^\S*/", "", r)[:400] for r in err.splitlines() if ": error" in r or ": note:" in r or "internal compiler" in r.lower()],
                       "signal": sorted(set(re.findall(r"SIG[A-Z]+", err)))}
    i, n = row["interpreter"], row["aot"]
    same = (i["exit"], i["trace"], i["diag"]) == (n["exit"], n["trace"], n["diag"])
    kind = ("timeout" if "timeout" in (i["exit"], n["exit"]) else "crash" if any(e["exit"] not in (0, 65) or e["signal"] for e in (i, n)) else
            "limit" if not same and i["exit"] == 0 and any("the native engine allows" in x for x in n["diag"]) else
            "differ" if not same else "rejected" if not i["trace"] else "ok" if i["exit"] == 0 else "fail" + i["trace"][0][1])
    row["kind"] = kind; tot[kind] = tot.get(kind, 0) + 1
    print(json.dumps(row), flush=True)
print("TOTAL", json.dumps(tot, sort_keys=True))
