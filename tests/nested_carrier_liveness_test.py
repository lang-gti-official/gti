#!/usr/bin/env python3
"""A nested carrier's loans stay live for every use through its references.

Generates programs that store a reference one to four carrier levels deep
(`Keep`, `Pack{Keep}`, `Box3{Pack{Keep}}`, `Box4{...}`), change the source and
then use the reference through the outer carrier: a method, an index, a copy,
a helper, a range loop, the whole carrier passed on, an alias, a move, a loop,
a lambda, a rebinding, a method of an inner carrier, a later loop iteration
and a change on one branch. Each must be rejected with GTI-S2017. Nearby
programs must compile: the last use before the change, a fresh carrier after
it, a disjoint field changed or the source read while the carrier is live.
Further families cover a field past the stored reference, carriers storing
references to carriers, scalar and global referents, a helper that changes
the source and an interface call. rustc 1.99 gives the same verdict for the
Rust analog of every case.

Not generated here:
- a source reached through a `mut` method (`Keep(s.items())` then a shared
  `s.reset()`): it needs the exclusive-result rule, which is separate work;
- an index through a stored reference whose source is a shared method's
  result, at two or more levels (`Pack p{Keep(s.peek())}`, `p.inner.v[0]`),
  which stops with GTI-B0001 on main as well;
- writes through a `mut` reference stored two or more levels deep, which are
  rejected (GTI-B0001 on main): the outer carrier's loan is not derived from
  the parameter's.
"""

import argparse
import concurrent.futures
import itertools
import os
import pathlib
import re
import subprocess
import sys
import tempfile

HEAD = """import std.vector;
struct Store {
  mut std::vector<int> data;
  mut std::vector<int> other;
  Store() : data(std::vector<int>()), other(std::vector<int>()) {}
  std::vector<int>& peek() { return this.data; }
};
struct Keep<lifetime a> { std::vector<int>&<a> v; Keep(std::vector<int>&<a> v) : v(v) {} int size() { return int(this.v.size()); } };
struct Pack<lifetime a> { Keep<a> inner; Pack(Keep<a> k) : inner(k) {} };
struct Box3<lifetime a> { Pack<a> pack; Box3(Pack<a> p) : pack(p) {} };
struct Box4<lifetime a> { Box3<a> box; Box4(Box3<a> b) : box(b) {} };
struct Row { mut std::vector<int> cells; Row() : cells(std::vector<int>()) {} };
struct Store2 { mut Row row; mut int n = 0; Store2() : row(Row()) {} };
struct RowKeep<lifetime a> { Row&<a> r; RowKeep(Row&<a> r) : r(r) {} };
struct RowPack<lifetime a> { RowKeep<a> inner; RowPack(RowKeep<a> k) : inner(k) {} };
struct RowBox<lifetime a> { RowPack<a> pack; RowBox(RowPack<a> p) : pack(p) {} };
struct KeepRef<lifetime a> { Keep<a>&<a> k; KeepRef(Keep<a>&<a> k) : k(k) {} };
struct KeepRefRef<lifetime a> { KeepRef<a>&<a> rk; KeepRefRef(KeepRef<a>&<a> rk) : rk(rk) {} };
struct IKeep<lifetime a> { int&<a> e; IKeep(int&<a> e) : e(e) {} };
struct IPack<lifetime a> { IKeep<a> inner; IPack(IKeep<a> k) : inner(k) {} };
struct IBox<lifetime a> { IPack<a> pack; IBox(IPack<a> p) : pack(p) {} };
interface Sized { int size(); };
class SizedPack<lifetime a> : public Sized {
  Pack<a> pack;
public:
  SizedPack(Pack<a> p) : pack(p) {}
  int size() override { return int(this.pack.inner.v.size()); }
};
int size_of(std::vector<int>& v) { return int(v.size()); }
int sized(Sized& z) { return z.size(); }
void wipe(mut Store& s) { s.data.clear(); }
int total1<lifetime a>(Keep<a>& c) { return int(c.v.size()); }
int total2<lifetime a>(Pack<a>& c) { return int(c.inner.v.size()); }
int total3<lifetime a>(Box3<a>& c) { return int(c.pack.inner.v.size()); }
int total4<lifetime a>(Box4<a>& c) { return int(c.box.pack.inner.v.size()); }
mut int g_n = 0;
"""
MAIN = ("int main() { mut Store s{}; s.data.push_back(1); mut Store2 t{}; "
        "t.row.cells.push_back(1); return f(s, t, true) * 0; }\n")

# Depth: carrier type, construction from a source, path to the vector.
DEPTH = {
    1: ("Keep", "Keep c{%s};", ".v"),
    2: ("Pack", "Pack c{Keep(%s)};", ".inner.v"),
    3: ("Box3", "Box3 c{Pack(Keep(%s))};", ".pack.inner.v"),
    4: ("Box4", "Box4 c{Box3(Pack(Keep(%s)))};", ".box.pack.inner.v"),
}
# Source: expression, setup, changes of the source.
SOURCES = {
    "field": ("s.data", "", {"clear": "s.data.clear();",
                             "assign": "s.data = std::vector<int>();",
                             "push": "s.data.push_back(1);",
                             "helper": "wipe(s);"}),
    "peek": ("s.peek()", "", {"clear": "s.data.clear();",
                              "assign": "s.data = std::vector<int>();"}),
    "local": ("local", "  mut std::vector<int> local{};\n  local.push_back(4);\n",
              {"clear": "local.clear();",
               "assign": "local = std::vector<int>();"}),
}


def uses(depth, source):
    kind, _, path = DEPTH[depth]
    forms = {
        "size": ("", f"return int(c{path}.size());"),
        "copy": ("", f"std::vector<int> copy = c{path}.clone(); return int(copy.size());"),
        "helper": ("", f"return size_of(c{path});"),
        "range": ("", f"mut int sum = 0; for (int x : c{path}) {{ sum += x; }} return sum;"),
        "whole": ("", f"return total{depth}(c);"),
        "alias": (f"{kind}& r = c;", f"return int(r{path}.size());"),
        "moved": (f"{kind} q = std::move(c);", f"return int(q{path}.size());"),
        "loop": ("", f"mut int sum = 0; for (mut int i = 0; i < 2; i += 1) {{ sum += int(c{path}.size()); }} return sum;"),
        "lambda": (f"auto g = [&c]() -> int {{ return int(c{path}.size()); }};", "return g();"),
        "rebind": ("", f"std::vector<int>& w = c{path}; return int(w.size());"),
    }
    if depth == 1 or source != "peek":
        forms["index"] = ("", f"return c{path}[0u64];")
    if depth >= 2:
        forms["keep_method"] = ("", f"return c{path[:-2]}.size();")
    return forms


def cases():
    out = {}

    def add(name, expect, body):
        out[name] = (expect, HEAD + "int f(mut Store& s, mut Store2& t, bool flag) {\n"
                     + body + "}\n" + MAIN)

    for depth, (source, (expr, setup, changes)) in itertools.product(DEPTH, SOURCES.items()):
        _, build, path = DEPTH[depth]
        carrier = build % expr
        for (change, statement), (use, (before, after)) in itertools.product(
                changes.items(), uses(depth, source).items()):
            add(f"d{depth}_{source}_{change}_{use}", "reject",
                f"{setup}  {carrier}\n  {before}\n  {statement}\n  {after}\n")
        first = next(iter(changes.values()))
        add(f"d{depth}_{source}_branch", "reject",
            f"{setup}  {carrier}\n  if (flag) {{ {first} }}\n  return int(c{path}.size());\n")
        add(f"d{depth}_{source}_loop_carried", "reject",
            f"{setup}  {carrier}\n  mut int sum = 0;\n  for (mut int i = 0; i < 2; i += 1) {{ sum += int(c{path}.size()); {first} }}\n  return sum;\n")
        add(f"d{depth}_{source}_last_use_first", "accept",
            f"{setup}  {carrier}\n  int n = int(c{path}.size());\n  {first}\n  return n;\n")
        again = carrier.replace(" c{", " c2{")
        add(f"d{depth}_{source}_rebuilt", "accept",
            f"{setup}  {carrier}\n  int n = int(c{path}.size());\n  {first}\n  {again}\n  return n + int(c2{path}.size());\n")
        if source == "field":
            add(f"d{depth}_field_disjoint", "accept",
                f"  {carrier}\n  s.other.clear();\n  s.other.push_back(2);\n  return int(c{path}.size());\n")
        if source != "local":
            add(f"d{depth}_{source}_shared_read", "accept",
                f"  {carrier}\n  int m = int(s.data.size());\n  return m + int(c{path}.size());\n")
        if source == "peek":
            # A shared method's result borrows the whole receiver, as in Rust.
            add(f"d{depth}_peek_other_field", "reject",
                f"  {carrier}\n  s.other.clear();\n  return int(c{path}.size());\n")
        if source == "local":
            add(f"d{depth}_local_disjoint", "accept",
                f"{setup}  mut std::vector<int> spare{{}};\n  {carrier}\n  spare.clear();\n  return int(c{path}.size());\n")

    rows = {1: ("RowKeep c{t.row};", ".r"), 2: ("RowPack c{RowKeep(t.row)};", ".inner.r"),
            3: ("RowBox c{RowPack(RowKeep(t.row))};", ".pack.inner.r")}
    for depth, (carrier, path) in rows.items():
        for change, statement in {"clear": "t.row.cells.clear();", "assign": "t.row = Row();"}.items():
            add(f"row{depth}_{change}", "reject",
                f"  {carrier}\n  {statement}\n  return int(c{path}.cells.size());\n")
        add(f"row{depth}_disjoint", "accept",
            f"  {carrier}\n  t.n = 4;\n  return int(c{path}.cells.size()) + t.n;\n")
        add(f"row{depth}_last_use_first", "accept",
            f"  {carrier}\n  int n = int(c{path}.cells.size());\n  t.row.cells.clear();\n  return n;\n")

    add("chain2", "reject", "  Keep k{s.data};\n  KeepRef o{k};\n  s.data.clear();\n  return int(o.k.v.size());\n")
    add("chain3", "reject", "  Keep k{s.data};\n  KeepRef o{k};\n  KeepRefRef oo{o};\n  s.data.clear();\n  return int(oo.rk.k.v.size());\n")
    add("chain_packed", "reject", "  Pack p{Keep(s.data)};\n  KeepRef o{p.inner};\n  s.data.clear();\n  return int(o.k.v.size());\n")
    add("chain3_last_use_first", "accept",
        "  Keep k{s.data};\n  KeepRef o{k};\n  KeepRefRef oo{o};\n  int n = int(oo.rk.k.v.size());\n  s.data.clear();\n  return n;\n")
    ints = {2: ("IPack c{IKeep(%s)};", ".inner.e"), 3: ("IBox c{IPack(IKeep(%s))};", ".pack.inner.e")}
    for depth, (carrier, path) in ints.items():
        add(f"int{depth}_write", "reject", f"  {carrier % 't.n'}\n  t.n = 5;\n  return c{path};\n")
        add(f"int{depth}_last_use_first", "accept", f"  {carrier % 't.n'}\n  int n = c{path};\n  t.n = 5;\n  return n;\n")
        add(f"global{depth}_write", "reject", f"  {carrier % 'g_n'}\n  g_n = 5;\n  return c{path};\n")
    add("interface", "reject", "  SizedPack c{Pack(Keep(s.data))};\n  s.data.clear();\n  return sized(c);\n")
    add("interface_alias", "reject",
        "  SizedPack c{Pack(Keep(s.data))};\n  Sized& z = c;\n  s.data.clear();\n  return z.size();\n")
    add("interface_last_use_first", "accept",
        "  SizedPack c{Pack(Keep(s.data))};\n  int n = sized(c);\n  s.data.clear();\n  return n;\n")
    return out


def check(compiler, stdlib, directory, name, expect, source):
    path = directory / f"{name}.gti"
    path.write_text(source)
    result = subprocess.run(
        [str(compiler), str(path), "--emit-mir", "-o", str(directory / f"{name}.mir")],
        env=dict(os.environ, GTI_STDLIB_PATH=str(stdlib)),
        capture_output=True, text=True, timeout=300)
    codes = sorted(set(re.findall(r"error\[(GTI-[A-Z]\d{4})\]", result.stdout + result.stderr)))
    if expect == "accept" and result.returncode == 0:
        return None
    if expect == "reject" and result.returncode != 0 and codes == ["GTI-S2017"]:
        return None
    return f"{name}: expected {expect}, got exit {result.returncode} {codes}"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler", type=pathlib.Path)
    parser.add_argument("stdlib", type=pathlib.Path)
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    args = parser.parse_args()
    generated = cases()
    with tempfile.TemporaryDirectory(prefix="gti-nested-carrier-") as temporary:
        directory = pathlib.Path(temporary)
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            failures = [failure for failure in pool.map(
                lambda item: check(args.compiler, args.stdlib, directory, item[0], *item[1]),
                generated.items()) if failure]
    rejected = sum(expect == "reject" for expect, _ in generated.values())
    print(f"nested carrier liveness: {len(generated)} cases "
          f"({rejected} rejected, {len(generated) - rejected} accepted), "
          f"{len(failures)} failed")
    if failures:
        print("\n".join("FAIL " + failure for failure in failures))
        sys.exit(1)


if __name__ == "__main__":
    main()
