#!/usr/bin/env python3
"""v89_deadassign: assignment over an object ended in place (destroy_at, take_at, relocate_at), then variants that
construct again and move out. 4 types x 4 places x 3 endings x 3 tails = 144 macro programs, both engines, full budget,
storage off. usage: v89_deadassign.py GTI TEMPLATEDIR OUT [case...]   (TEMPLATEDIR = tests/slow/project/procedural_ordinary_parity)
One JSON row per case on stdout; last line TOTAL. A row is 'equal' when exit, traces and diagnostics agree."""
import os, re, shutil, subprocess, sys, json
from pathlib import Path
assert not [k for k in os.environ if k.startswith("GTI_NATIVE_MACRO")]
gti, src, out, only = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3]), set(sys.argv[4:])
TYPES = {"tok": ("Tok", "Tok::Num(1)", 'Tok::Word(std::string("abc"))'),
         "own": ("Own", 'Own(std::string("abc"))', 'Own(std::string("abcd"))'),
         "int": ("int", "1", "2"),
         "str": ("std::string", 'std::string("a")', 'std::string("bb")')}
PRE = ("import std.vector;\nimport std.utility;\nexport enum class Tok { End, Word(std::string text), Num(int n) };\n"
       "export class Own { public: mut std::string s; constexpr Own(std::string a) : s(std::move(a)) {} };\n")
def program(t, place, end, tail):
    T, v1, v2 = TYPES[t]
    pre = PRE + (f"export class Hold {{ public: mut {T} t = {v1}; constexpr Hold() {{}} }};\n" if place == "field" else "")
    decl, P, PTR = {"local": (f"mut {T} t = {v1};", "t", "&t"), "field": ("mut Hold h{};", "h.t", "&h.t"),
                    "array": (f"mut {T}[2] a = {{{v1}, {v1}}};", "a[1]", "&a[1]"),
                    "vecptr": (f"mut std::vector<{T}> v{{}}; v.push_back({v1});", "*p", "p")}[place]
    s = [f"mut {T}* p = &v[0];"] if place == "vecptr" else []
    s += {"destroy": [f"std::destroy_at({PTR});"], "take": [f"auto k = std::take_at({PTR});"],
          "reloc": [f"mut {T} spare = {v1};", "std::destroy_at(&spare);", f"std::relocate_at(&spare, {PTR});"]}[end]
    s += {"assign": [f"{P} = {v2};"], "ctor_assign": [f"std::construct_at({PTR}, {v1});", f"{P} = {v2};"],
          "ctor_move_assign": [f"std::construct_at({PTR}, {v1});", f"{T} u = std::move({P});", f"{P} = {v2};"]}[tail]
    return pre, decl + " unsafe { " + " ".join(s) + " } return 42;"
CASES = {f"{t}_{pl}_{e}_{tl}": program(t, pl, e, tl) for t in TYPES for pl in ("local", "field", "array", "vecptr")
         for e in ("destroy", "take", "reloc") for tl in ("assign", "ctor_assign", "ctor_move_assign")}
out.mkdir(parents=True, exist_ok=True)
shutil.copy(src / "main.gti", out / "main.gti")
template = (src / "library.gti").read_text()
marker = "constexpr int helper() {\n  return 42;\n}"
assert template.count(marker) == 1
os.chdir(out)
TR = r"macro-execution engine=%s steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)"
tot = {}
for name, (prelude, body) in CASES.items():
    if only and name not in only: continue
    Path("library.gti").write_text(template.replace("// prelude\n", prelude + "\n").replace(marker, "constexpr int helper() {\n  " + body + "\n}"))
    row = {"case": name}
    for engine in ("interpreter", "aot"):
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1", GTI_MACRO_DISABLE_CACHE="1")
        env.pop("GTI_MACRO_CACHE_NAMESPACE", None)
        d = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull, "--constexpr-steps", "1000000"], env=env, capture_output=True, text=True, timeout=300)
        row[engine] = {"exit": d.returncode, "trace": re.findall(TR % engine, d.stderr),
                       "diag": [re.sub(r"^\S*/", "", r) for r in d.stderr.splitlines() if ": error" in r or ": note:" in r or "internal compiler" in r.lower()]}
    i, n = row["interpreter"], row["aot"]
    row["equal"] = i == n
    kind = ("crash" if any(e["exit"] not in (0, 65) for e in (i, n)) else "differ" if not row["equal"] else
            "rejected" if not i["trace"] else "ok" if i["exit"] == 0 else "fail" + i["trace"][0][1])
    row["kind"] = kind; tot[kind] = tot.get(kind, 0) + 1
    print(json.dumps(row), flush=True)
print("TOTAL", json.dumps(tot, sort_keys=True))
