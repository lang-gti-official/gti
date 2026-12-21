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
the source and an interface call.

The `built_` family builds a carrier `b` from the reference stored one to
three levels deep, with a constructor, a helper returning a carrier, a copy
out of another carrier or a loop, and through an alias of the outer carrier,
a carrier built from another built carrier or a carrier holding a reference
to a carrier. It then uses `b` itself: by reference, by value, its method, a
copy, a getter, a lambda capture by reference or by copy, a vector of
carriers, another carrier built from it or a carrier reference to it. The
source is a field of a reference parameter, a local, a global or a
`mut std::vector<int>&` parameter. A change of the source before that use
must be rejected; the use first, then the change, must compile.

The `assigned_` family reads an element through the `mut` reference a carrier
stores (`holder.items[0u64]`), stores a borrow made from it into an existing
local, a field, a vector or through a helper, on one branch or in a loop, and
then writes through the carrier (`holder.drop_all()`) before using it. Such a
store can drop the borrow's link to the carrier, or its loan can end with the
loop body, so the write does not see it. These programs must not compile. They
stop with GTI-S2017 or, where the verifier refuses the read itself, with
GTI-B0001 as on main. The same programs that only read, or write after the
last use, compile where the link is kept. `assigned_nested_` programs write
through a carrier that is a by-value field of another (`pair.inner.drop_all()`),
which is not a use of the outer carrier's loan.

rustc 1.99 gives the same verdict for the Rust analog of every case.

Not generated here:
- a source reached through a `mut` method or a mutable `operator[]`
  (`Keep(s.items())` then a shared `s.reset()`): the exclusive-result rule
  covers it, in `tests/ui/borrow/exclusive_results` and in
  `tests/ui/borrow/nested_carrier_liveness/exclusive_index_results*.gti`;
- an index through a stored reference whose source is a shared method's
  result, at two or more levels (`Pack p{Keep(s.peek())}`, `p.inner.v[0]`),
  which stops with GTI-B0001 on main as well;
- writes through a `mut` reference stored two or more levels deep, which are
  rejected (GTI-B0001 on main): the outer carrier's loan is not derived from
  the parameter's;
- the accepted `built_` programs in `BUILT_UNSUPPORTED`, which GTI rejects on
  main as well;
- `assigned_` programs that read through a method instead
  (`wrap(holder.front())`, then `holder.drop_all()`), which main accepts too
  (#1202), and those that only read but stop with GTI-B0001 on main and here.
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
struct RefPack<lifetime a> { KeepRef<a> inner; RefPack(KeepRef<a> r) : inner(r) {} };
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
int byval1<lifetime a>(Keep<a> k) { return int(k.v.size()); }
std::vector<int>&<a> stored<lifetime a>(Keep<a>& k) { return k.v; }
Keep<a> make<lifetime a>(std::vector<int>&<a> v) { return Keep(v); }
mut int g_n = 0;
mut std::vector<int> g_v{};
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


# A carrier `b` built from the reference stored in carrier `k`, then used
# whole: depth of `k`, its construction and the path to the reference.
BUILT_DEPTH = {
    1: ("Keep k{%s};", "k.v"),
    2: ("Pack k{Keep(%s)};", "k.inner.v"),
    3: ("Box3 k{Pack(Keep(%s))};", "k.pack.inner.v"),
}
# Source: setup, expression, change. `param` is a helper's
# `mut std::vector<int>&` parameter.
BUILT_SOURCES = {
    "field": ("", "s.data", "s.data.clear();"),
    "local": ("  mut std::vector<int> local{};\n  local.push_back(4);\n", "local", "local.clear();"),
    "global": ("", "g_v", "g_v = std::vector<int>();"),
    "param": ("", "v", "v.clear();"),
}
# How `b` is built from the stored reference.
BUILT_MAKE = {
    "ctor": "Keep b{%s};",
    "make": "Keep b = make(%s);",
    "packed": "Pack b0{Keep(%s)};\n  Keep b = b0.inner;",
    "loop": ("std::vector<int> spare{};\n  mut Keep b{spare};\n"
             "  for (mut int i = 0; i < 2; i += 1) { b = Keep(%s); }"),
}
# Whole uses of `b`: setup before the change, a statement after it, the value.
BUILT_USES = {
    "ref": ("", "", "total1(b)"),
    "byval": ("", "", "byval1(b)"),
    "method": ("", "", "b.size()"),
    "copy": ("", "Keep b2 = b;", "total1(b2)"),
    "getter": ("std::vector<int>& r = stored(b);", "", "int(r.size())"),
    "lambda": ("auto h = [&b]() -> int { return b.size(); };", "", "h()"),
    "lambda_copy": ("auto h = [b]() -> int { return int(b.v.size()); };", "", "h()"),
    "vector": ("mut std::vector<Keep> vs{};\n  vs.push_back(b);", "", "total1(vs[0u64])"),
    "chain": ("Keep b2{b.v};", "", "total1(b2)"),
    "keepref": ("KeepRef o{b};", "", "int(o.k.v.size())"),
}
# Further ways to reach the stored reference: an alias of the carrier, a
# carrier built from another built carrier and a carrier holding a reference
# to the carrier.
BUILT_SHAPES = {
    "alias": "Pack k{Keep(%s)};\n  Pack& kr = k;\n  Keep b{kr.inner.v};",
    "packchain": "Pack k{Keep(%s)};\n  Pack q{Keep(k.inner.v)};\n  Keep b{q.inner.v};",
    "refpack": "Pack k{Keep(%s)};\n  RefPack q{KeepRef(k.inner)};\n  Keep b{q.inner.k.v};",
}

# Programs rustc accepts that GTI rejects on main as well; their rejected
# counterparts are generated.
BUILT_UNSUPPORTED = {
    # #1201: a getter or a lambda copy of a carrier built from a carrier that
    # stores a reference to storage behind a `mut` reference parameter
    # (GTI-S2017 here, GTI-B0001 on main).
    "built_d1_field_ctor_getter_ok",
    "built_d1_field_ctor_lambda_copy_ok",
    "built_d1_param_ctor_getter_ok",
    "built_d1_param_ctor_lambda_copy_ok",
    # GTI-B0001 on main and here: `make` given a reference to a global stored
    # in a carrier, and an alias of a carrier storing a reference parameter's
    # referent.
    "built_d1_global_make_ref_ok",
    "built_d1_global_make_byval_ok",
    "built_d2_global_make_ref_ok",
    "built_d2_global_make_byval_ok",
    "built_d3_global_make_ref_ok",
    "built_d3_global_make_byval_ok",
    "built_alias_param_ok",
}


ASSIGNED_HEAD = """import std.string;
import std.string_view;
import std.utility;
import std.vector;
class View<lifetime a> { int&<a> value; public: View(int&<a> value) : value(value) {} int get() { return this.value; } int&<a> ref() { return this.value; } };
struct Box<lifetime a> { mut View<a> v; Box(View<a> v) : v(v) {} };
class Holder<lifetime a> {
public:
  mut std::vector<int>&<a> items;
  Holder(mut std::vector<int>&<a> items) : items(items) {}
  void drop_all() mut { this.items.clear(); this.items.shrink_to_fit(); }
};
class Names<lifetime a> {
public:
  mut std::vector<std::string>&<a> items;
  Names(mut std::vector<std::string>&<a> items) : items(items) {}
  void drop_all() mut { this.items.clear(); this.items.shrink_to_fit(); }
};
struct Pair<lifetime a> { mut Holder<a> inner; Pair(Holder<a> h) : inner(std::move(h)) {} };
void drop_through(mut Holder<_>& holder) { holder.drop_all(); }
void consume(mut Holder<_> holder) { holder.drop_all(); }
View<a> wrap<lifetime a>(int&<a> x) { return View<a>(x); }
View<a> again<lifetime a>(View<a> v) { return v; }
void put<lifetime a>(mut View<a>& dst, View<a> v) { dst = v; }
std::string_view text_of(std::string& s) { return s.view(); }
"""
# How a borrow is made from the element: statements before the store, value.
ASSIGNED_VALUES = {
    "wrap": ("", "wrap(holder.items[0u64])"),
    "again": ("", "again(wrap(holder.items[0u64]))"),
    "ref": ("int& e = holder.items[0u64]; ", "wrap(e)"),
    "view": ("View<_> t = wrap(holder.items[0u64]); ", "wrap(t.ref())"),
    "copy": ("View<_> t = wrap(holder.items[0u64]); ", "t"),
}
# Where it is stored: %(p)s statements before, %(x)s the value, %(w)s a write.
ASSIGNED_LOCAL = "mut View<_> view = View<_>(other); "
ASSIGNED_STORES = {
    "init": "%(p)sView<_> view = %(x)s; %(w)s return view.get();",
    "set": ASSIGNED_LOCAL + "%(p)sview = %(x)s; %(w)s return view.get();",
    "if": ASSIGNED_LOCAL + "if (other > 0) { %(p)sview = %(x)s; } %(w)s return view.get();",
    "else": ASSIGNED_LOCAL + "if (other > 5) { view = View<_>(other); } else { %(p)sview = %(x)s; } %(w)s return view.get();",
    "loop": ASSIGNED_LOCAL + "for (mut int i = 0; i < 2; i += 1) { %(p)sview = %(x)s; } %(w)s return view.get();",
    "next_iteration": ASSIGNED_LOCAL + "mut int sum = 0; for (mut int i = 0; i < 2; i += 1) { if (i > 0) { %(w)s sum += view.get(); } %(p)sview = %(x)s; } return sum;",
    "field": "mut Box<_> box{View<_>(other)}; %(p)sbox.v = %(x)s; %(w)s return box.v.get();",
    "push": "mut std::vector<View<_>> views{}; %(p)sviews.push_back(%(x)s); %(w)s return views[0u64].get();",
    "element": "mut std::vector<View<_>> views{}; views.push_back(View<_>(other)); %(p)sviews[0u64] = %(x)s; %(w)s return views[0u64].get();",
    "helper": ASSIGNED_LOCAL + "%(p)sput(view, %(x)s); %(w)s return view.get();",
    "chain": ASSIGNED_LOCAL + "mut View<_> first = View<_>(other); %(p)sfirst = %(x)s; view = first; %(w)s return view.get();",
    "used_first": ASSIGNED_LOCAL + "%(p)sview = %(x)s; int got = view.get(); %(w)s return got;",
}
ASSIGNED_TEXT_VALUES = {
    "view": ("", "holder.items[0u64].view()"),
    "function": ("", "text_of(holder.items[0u64])"),
    "ref": ("std::string& e = holder.items[0u64]; ", "e.view()"),
}
ASSIGNED_TEXT = 'mut std::string_view text = "x"; '
ASSIGNED_TEXT_STORES = {
    "init": "%(p)sstd::string_view text = %(x)s; %(w)s return int(text.size());",
    "set": ASSIGNED_TEXT + "%(p)stext = %(x)s; %(w)s return int(text.size());",
    "if": ASSIGNED_TEXT + "if (other > 0) { %(p)stext = %(x)s; } %(w)s return int(text.size());",
    "loop": ASSIGNED_TEXT + "for (mut int i = 0; i < 2; i += 1) { %(p)stext = %(x)s; } %(w)s return int(text.size());",
    "push": "mut std::vector<std::string_view> texts{}; %(p)stexts.push_back(%(x)s); %(w)s return int(texts[0u64].size());",
}
# Programs that keep the link, so the ones that never write compile. A write
# after the last use compiles for these values as well.
ASSIGNED_ACCEPTED = {
    "wrap": {"init"},
    "ref": {"init"},
    "copy": {"init"},
    "view": {"init", "set", "field", "chain", "helper", "used_first"},
}


def assigned_cases(out):
    def emit(name, expect, setup, body):
        out[name] = (expect, ASSIGNED_HEAD + "int main() {\n  int other = 1;\n"
                     + setup + "  " + body + "\n}\n")

    writes = {"write": "holder.drop_all();",
              "field_write": "holder.items.clear();"}
    numbers = ("  mut std::vector<int> owner{};\n  owner.push_back(41);\n"
               "  mut Holder<_> holder{owner};\n")
    names = ("  mut std::vector<std::string> owner{};\n"
             "  owner.push_back(std::string(\"text\"));\n"
             "  mut Names<_> holder{owner};\n")
    for family, setup, values, stores, accepted in (
            ("assigned", numbers, ASSIGNED_VALUES, ASSIGNED_STORES, ASSIGNED_ACCEPTED),
            ("assigned_text", names, ASSIGNED_TEXT_VALUES, ASSIGNED_TEXT_STORES,
             dict.fromkeys(ASSIGNED_TEXT_VALUES, {"init"}))):
        for value, (before, made) in values.items():
            for store, body in stores.items():
                kept = store in accepted.get(value, ())
                for write, statement in writes.items():
                    if store != "used_first":
                        emit(f"{family}_{value}_{store}_{write}", "stop", setup,
                             body % {"p": before, "x": made, "w": statement})
                    elif kept:
                        emit(f"{family}_{value}_{store}_{write}", "accept", setup,
                             body % {"p": before, "x": made, "w": statement})
                if kept:
                    emit(f"{family}_{value}_{store}_read", "accept", setup,
                         body % {"p": before, "x": made, "w": ""})
    pair = ("  mut std::vector<int> owner{};\n  owner.push_back(41);\n"
            "  mut Pair<_> pair{Holder<_>(owner)};\n")
    for use, body in {
            "ref": "int& e = pair.inner.items[0u64]; %s return e;",
            "view": "View<_> view = wrap(pair.inner.items[0u64]); %s return view.get();",
            "set": ASSIGNED_LOCAL + "view = wrap(pair.inner.items[0u64]); %s return view.get();"}.items():
        for write, statement in {
                "method": "pair.inner.drop_all();",
                "helper": "drop_through(pair.inner);",
                "move": "consume(std::move(pair.inner));",
                "field": "pair.inner.items.clear();"}.items():
            emit(f"assigned_nested_{use}_{write}", "stop", pair, body % statement)


def built_cases(add):
    def emit(name, source, build, use):
        setup, expr, change = BUILT_SOURCES[source]
        before, after, value = BUILT_USES[use]
        for expect, suffix in (("reject", "bad"), ("accept", "ok")):
            if f"{name}_{suffix}" in BUILT_UNSUPPORTED:
                continue
            if expect == "reject":
                lines = [build % expr, before, change, after, f"return {value};"]
            else:
                lines = [build % expr, before, after, f"int n = {value};", change, "return n;"]
            body = setup + "".join(f"  {line}\n" for line in lines if line)
            helper = ""
            if source == "param":
                helper = "int g(mut std::vector<int>& v) {\n" + body + "}\n"
                body = "  return g(s.data);\n"
            add(f"{name}_{suffix}", expect, body, helper)

    for depth, (carrier, path) in BUILT_DEPTH.items():
        for source in BUILT_SOURCES:
            for make, build in BUILT_MAKE.items():
                for use in BUILT_USES if make == "ctor" else ("ref", "byval"):
                    emit(f"built_d{depth}_{source}_{make}_{use}", source,
                         carrier + "\n  " + build % path, use)
    for shape, build in BUILT_SHAPES.items():
        for source in BUILT_SOURCES:
            emit(f"built_{shape}_{source}", source, build, "ref")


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

    def add(name, expect, body, helper=""):
        out[name] = (expect, HEAD + helper + "int f(mut Store& s, mut Store2& t, bool flag) {\n"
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
    built_cases(add)
    assigned_cases(out)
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
    if expect == "stop" and result.returncode != 0 and codes in (["GTI-S2017"], ["GTI-B0001"]):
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
    rejected = sum(expect != "accept" for expect, _ in generated.values())
    print(f"nested carrier liveness: {len(generated)} cases "
          f"({rejected} rejected, {len(generated) - rejected} accepted), "
          f"{len(failures)} failed")
    if failures:
        print("\n".join("FAIL " + failure for failure in failures))
        sys.exit(1)


if __name__ == "__main__":
    main()
