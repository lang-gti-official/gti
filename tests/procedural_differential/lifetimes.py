#!/usr/bin/env python3
"""Generated object-lifetime differential for procedural macro helpers.

Each case is a constexpr helper built from one value of each axis:

  shape       the root object: scalar, records, arrays, vectors, heap slot
  value       the type of the object whose lifetime changes
  designator  how the operation names it: by name, a pointer to the whole
              root, a field or element pointer, a reference parameter, this
  timing      whether the older pointer is formed before or after the change
  operation   take, destroy, construct, relocate (source or destination),
              whole move, field move, assignment, none
  later       what the helper does afterwards: read, write, reconstruct,
              read a sibling, read through the older pointer or a fresh one,
              or nothing until scope exit

A procedural macro calls each helper and expands to its result. Every case
is compiled with the interpreter and with forced native execution, replay
off, and compared on result, failure kind and position, steps and the
caller's diagnostic, then at step budgets around the end of the request
and of the helper. Cases both engines accept are also run as ordinary
compiled code, and the compile-time value must equal the run-time one.

Combinations that make no structural sense (a field pointer into a scalar)
are "not applicable"; programs the compiler rejects are "skipped". Both are
counted per axis value, so an axis value that never yields a valid program
is visible.

Classes, most serious last:
  match
  sweep-diff            equal at the full budget, different at a boundary
  native-refuses        native declined before execution
  native-fails-elsewhere  a different failure, diagnostic or result
  known-interpreter-bug native succeeded where the interpreter refused, in
                        a case whose shape is assignment to a moved-from
                        value or record, which the interpreter refuses on
                        main although the language allows it (coordinator
                        ruling); not counted as a failure
  native-accepts        native succeeded where the interpreter refused
  native-refuses-interpreter-fails
                        native refused, and the interpreter failed too
                        (listed apart from native-refuses)
  native-value-diff     equal traces, but native's macro value differs from
                        the compiled program's run-time value
  worker-terminated     the native worker died
  native-refuses-ordinary-accepts
                        native refused a phase 4 (b) value type that the
                        same helper compiled as an ordinary program accepts
  both-unstaged         both engines rejected the program before running it,
                        with the same message, and the same helper compiled
                        alone as an ordinary program fails with GTI-B0001
                        (a compiler bug outside macros; reported, not
                        failing the run); otherwise interpreter-missing
  both-refuse-staging   both engines refused to stage the macro with the
                        same "could not be staged as verified MIR"
                        diagnostic, and the same helper compiles as an
                        ordinary program (a macro staging gap outside
                        phase 4; listed on its own line, not failing)
  runtime-diff          both engines agree, the compiled program differs
                        (an interpreter bug)
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import hashlib
import itertools
import json
import os
import random
import re
import sys as _sys
from pathlib import Path as _Path
_sys.path.insert(0, str(_Path(__file__).resolve().parent / "phase6"))
import native_texts as NT  # noqa: E402  (both refusal wordings)
# Whether the compiler under test has the Phase 7 wording; set from --gti in main().
# From such a compiler the wording before Phase 7 is an error (NT.Unknown).
PRODUCT_TEXTS = False
import subprocess
import sys
import time
from dataclasses import dataclass, field, asdict
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import host_rerun as H  # noqa: E402

# ---------------------------------------------------------------- axes

SHAPES = ["scalar", "rec1", "rec2", "empty", "nested", "array", "array1",
          "array_in_rec", "rec_vector", "vector_elem", "heap"]
VALUES = ["i8", "i32", "u64", "bool", "char", "f32", "f64", "enum", "vector",
          "payload", "string_view", "pointer", "pointer_cmp", "string",
          "owner"]
DESIGNATORS = ["direct", "whole", "field1", "field2", "elem_const",
               "elem_rt", "refparam", "this"]
TIMINGS = ["before", "after"]
OPERATIONS = ["take", "destroy", "construct", "relocate_src",
              "relocate_dst", "move_whole", "move_field", "assign", "none"]
LATERS = ["read", "write", "reconstruct", "sibling", "older", "fresh",
          "older_ref",
          "scope_exit"]
SCOPES = ["function", "block", "break", "continue", "return"]
AXES = {"shape": SHAPES, "value": VALUES, "designator": DESIGNATORS,
        "timing": TIMINGS, "operation": OPERATIONS, "later": LATERS}
AXES["scope"] = SCOPES
AXIS_NAMES = list(AXES)


@dataclass(frozen=True)
class Case:
    shape: str
    value: str
    designator: str
    timing: str
    operation: str
    later: str
    scope: str = "function"

    @property
    def key(self) -> str:
        return "/".join(getattr(self, a) for a in AXIS_NAMES)


class NotApplicable(Exception):
    pass


# ---------------------------------------------------------- value types

@dataclass
class Value:
    type: str
    v0: str
    v1: str
    score: str            # body of `constexpr int sc_<key>(T& x)`
    decls: str = ""       # module-level declarations it needs
    anchors: bool = False  # needs the helper's anchor locals


def value_spec(key: str) -> Value:
    return {
        "i8": Value("int8_t", "int8_t(5)", "int8_t(7)", "return int(x);"),
        "i32": Value("int", "5", "7", "return x;"),
        "u64": Value("uint64_t", "5u64", "7u64", "return int(x);"),
        "bool": Value("bool", "true", "false", "return x ? 1 : 2;"),
        "char": Value("char", "'a'", "'b'", "return x == 'a' ? 1 : 2;"),
        "f32": Value("float", "float(1.5)", "float(2.5)",
                     "return int(x * float(2));"),
        "f64": Value("double", "double(1.5)", "double(2.5)", "return int(x * 2.0);"),
        "enum": Value("Lv", "Lv::lo", "Lv::hi",
                      "return x == Lv::lo ? 1 : 2;",
                      "export enum class Lv { lo, hi };"),
        "payload": Value("Pe", "Pe::some(5)", "Pe::some(7)",
                         "switch (x) { case Pe::some(v): return v; "
                         "case Pe::none: return 0; }",
                         "export enum Pe { none, some(int v) };"),
        "string_view": Value("std::string_view", '"abc"', '"de"',
                             "return int(x.size());"),
        "pointer": Value("int*", "&anchor[0]", "&anchor[1]",
                         "unsafe { return *x; }", anchors=True),
        # Two elements of one array, so the score can compare the pointer
        # and do arithmetic on it as well as read through it.
        "pointer_cmp": Value("int*", "&anchor[0]", "&anchor[1]",
                         "unsafe { if (*x != 3 && *x != 4) { return *x; } "
                         "mut int k = *x - 3; mut int* b = x - k; "
                         "mut int* o = b + (1 - k); "
                         "mut int r = *x * 100 + *o * 10 + int(x - b); "
                         "if (b + k == x) { r = r + 1000; } "
                         "if (o != x) { r = r + 2000; } "
                         "if (x - b == k) { r = r + 4000; } return r; }",
                         anchors=True),
        # Built from literals, which take a different construction path.
        "string_lit": Value("std::string", 'std::string("abc")',
                            'std::string("de")', "return int(x.size());"),
        "string": Value("std::string", "mkstr(3)", "mkstr(5)",
                        "return int(x.size());",
                        "constexpr std::string mkstr(int n) { "
                        "mut std::string s{}; mut int i = 0; "
                        "while (i < n) { s.push_back('a'); i = i + 1; } "
                        "return s; }"),
        "vector": Value("std::vector<int>", "mkvec(1)", "mkvec(2)",
                        "return int(x.size());",
                        "constexpr std::vector<int> mkvec(int n) { "
                        "mut std::vector<int> v{}; mut int i = 0; "
                        "while (i < n) { v.push_back(i); i = i + 1; } "
                        "return v; }"),
        "owner": Value("std::unique_ptr<int>", "std::make_unique<int>(5)",
                       "std::make_unique<int>(7)", "return *x;"),
    }[key]


# ---------------------------------------------------------------- shapes

@dataclass
class Shape:
    decls: list[str]           # per-case class declarations
    root_type: str
    init: list[str]            # statements declaring `s`
    target: str                # lvalue path of the object of type T
    sibling: str | None
    make_root: str | None      # an expression of root_type holding v1
    record: bool               # has `this`
    whole_is_target: bool = False


def subst_root(path: str, root: str) -> str:
    """Re-root a path that starts at `s` (or `*s`)."""
    if path.startswith("*s"):
        return f"*({root}){path[2:]}"
    assert path.startswith("s"), path
    return f"({root}){path[1:]}"


def shape_spec(case: Case, T: Value, n: int) -> Shape:
    s, d = case.shape, case.designator
    t = T.type
    mv = "std::move"
    init = " = nullptr" if t.endswith("*") else ""
    if s == "scalar":
        return Shape([], t, [f"mut {t} s = {T.v0};"], "s", None, T.v1, False,
                     True)
    if s == "rec1":
        c = f"R1_{n}"
        return Shape([f"export class {c} {{ public: mut {t} f{init}; "
                      f"constexpr {c}({t} f) : f({mv}(f)) {{}} "
                      f"OPS }};"], c, [f"mut {c} s{{{T.v0}}};"], "s.f", None,
                     f"{c}({T.v1})", True)
    if s == "rec2":
        c = f"R2_{n}"
        decl = (f"export class {c} {{ public: mut {t} f{init}; mut {t} g{init}; "
                f"constexpr {c}({t} f, {t} g) : f({mv}(f)), g({mv}(g)) {{}} "
                f"OPS }};")
        target, sib = ("s.g", "s.f") if d == "field2" else ("s.f", "s.g")
        return Shape([decl], c, [f"mut {c} s{{{T.v0}, {T.v1}}};"], target, sib,
                     f"{c}({T.v1}, {T.v1})", True)
    if s == "empty":
        c = f"Em_{n}"
        return Shape([f"export class {c} {{ public: constexpr {c}() {{}} "
                      f"constexpr int v() {{ return 21; }} OPS }};"], c,
                     [f"mut {c} s{{}};"], "s", None, f"{c}()", True, True)
    if s == "nested":
        i, o = f"In_{n}", f"Ou_{n}"
        decls = [f"export class {i} {{ public: mut {t} f{init}; "
                 f"constexpr {i}({t} f) : f({mv}(f)) {{}} }};",
                 f"export class {o} {{ public: mut {i} a; mut {t} b{init}; "
                 f"constexpr {o}({i} a, {t} b) : a({mv}(a)), b({mv}(b)) {{}} "
                 f"OPS }};"]
        target, sib = ("s.b", "s.a.f") if d == "field2" else ("s.a.f", "s.b")
        return Shape(decls, o, [f"mut {o} s{{{i}({T.v0}), {T.v1}}};"], target,
                     sib, f"{o}({i}({T.v1}), {T.v1})", True)
    if s in ("array", "array1"):
        k = 2 if s == "array" else 1
        init = ", ".join([T.v0, T.v1][:k])
        idx = k - 1
        target = "s[i]" if d == "elem_rt" else f"s[{idx}]"
        return Shape([], f"{t}[{k}]", [f"mut {t}[{k}] s = {{{init}}};"],
                     target, "s[0]" if k == 2 else None, None, False)
    if s == "array_in_rec":
        c = f"Ar_{n}"
        decl = (f"export class {c} {{ public: mut {t}[2] a; "
                f"constexpr {c}({t} x, {t} y) : a({{{mv}(x), {mv}(y)}}) {{}} "
                f"OPS }};")
        target = "s.a[i]" if d == "elem_rt" else "s.a[1]"
        return Shape([decl], c, [f"mut {c} s{{{T.v0}, {T.v1}}};"], target,
                     "s.a[0]", f"{c}({T.v1}, {T.v1})", True)
    if s == "rec_vector":
        c = f"Vr_{n}"
        decl = (f"export class {c} {{ public: mut std::vector<{t}> a{{}}; "
                f"mut {t} b{init}; constexpr {c}({t} x, {t} y) : b({mv}(y)) "
                f"{{ this.a.push_back({mv}(x)); }} OPS }};")
        return Shape([decl], c, [f"mut {c} s{{{T.v0}, {T.v1}}};"], "s.b",
                     "s.a[0]", f"{c}({T.v1}, {T.v1})", True)
    if s == "vector_elem":
        target = "s[i]" if d == "elem_rt" else "s[1]"
        return Shape([], f"std::vector<{t}>",
                     [f"mut std::vector<{t}> s{{}};", f"s.push_back({T.v0});",
                      f"s.push_back({T.v1});"], target, "s[0]", None, False)
    if s == "heap":
        return Shape([], f"std::unique_ptr<{t}>",
                     [f"mut std::unique_ptr<{t}> s = "
                      f"std::make_unique<{t}>({T.v0});"], "*s", None,
                     f"std::make_unique<{t}>({T.v1})", False)
    raise AssertionError(s)


NOT_COPYABLE = {"owner", "string", "vector"}


def applicable(case: Case) -> str | None:
    """Why a combination is structurally meaningless, or None."""
    s, d = case.shape, case.designator
    if case.scope != "function":
        # The root ends at a scope exit; only an older pointer outlives it.
        if case.later not in ("older", "older_ref", "scope_exit") \
                or case.timing != "before":
            return "after the scope exit only an older pointer names it"
        if d == "whole":
            return "a pointer to the whole root needs a root-typed outer"
        if case.scope == "return" and case.value in ("pointer", "pointer_cmp"):
            return "the pointer value's anchors live in the returning frame"
    if s == "empty" and case.value != "i32":
        return "empty record holds no value"
    if s == "heap" and case.value == "owner":
        pass
    fields = {"rec1": {"field1"}, "rec2": {"field1", "field2"},
              "nested": {"field1", "field2"}, "rec_vector": {"field2"}}
    if d in ("field1", "field2") and d not in fields.get(s, set()):
        return f"{s} has no {d}"
    if d in ("elem_const", "elem_rt") and s not in (
            "array", "array1", "array_in_rec", "vector_elem"):
        return f"{s} has no element"
    if d == "this" and s not in ("rec1", "rec2", "empty", "nested",
                                 "array_in_rec", "rec_vector"):
        return f"{s} has no this"
    if d == "direct" and case.timing == "after":
        return "a by-name designator has no pointer to form"
    if case.later in ("older", "older_ref") and case.timing == "after":
        return "a pointer formed after the change is not older"
    if case.later in ("older", "fresh") and case.value in NOT_COPYABLE \
            and s != "empty":
        return ("the value cannot be copied out of the pointer; "
                "older_ref covers reading it in place")
    if d in ("whole",) and s in ("array", "array1"):
        return ("fixed arrays do not decay and no pointer-to-whole-array "
                "type is spelled")
    if case.operation == "move_field":
        if d != "direct":
            return "a field move names its source field by name"
        if s not in ("rec1", "rec2", "nested", "rec_vector"):
            return "a move source must be a field of a writable local"
        if case.later not in ("sibling", "scope_exit", "older", "older_ref"):
            return "the moved field cannot be named again"
    if case.later == "sibling" and s in ("scalar", "array1", "heap", "empty",
                                         "rec1"):
        return f"{s} has no sibling"
    if case.operation == "move_whole" and case.later in (
            "read", "write", "reconstruct", "sibling", "fresh"):
        return "the root was moved; later use by name is rejected statically"
    if (case.value in ("pointer", "pointer_cmp") and d in ("refparam", "this")
            and case.operation in ("construct", "relocate_src",
                                   "relocate_dst", "assign")):
        return "the replacement pointer is a helper local"
    if d == "whole" and case.operation in (
            "construct", "relocate_dst", "assign") and s in (
            "array", "array1", "vector_elem"):
        return "no whole-root value of this shape"
    return None


# ---------------------------------------------------------- one helper

def render(case: Case, n: int) -> tuple[list[str], str]:
    if COPY_FIRST:
        return copy_first(*render_plain(case, n))
    return render_plain(case, n)


def render_plain(case: Case, n: int) -> tuple[list[str], str]:
    """Module declarations and the helper `h_<n>` for one case."""
    if case.shape.startswith("pair_"):
        return render_pair(case, n)
    if case.operation == "ordinary":
        return render_ordinary(case, n)
    if case.operation == "heapclass":
        return render_heap(case, n)
    if case.operation == "loopbody":
        return render_loop(case, n)
    if case.operation == "btypes":
        return render_b(case, n)
    if case.operation == "ptrid":
        return render_pi(case, n)
    if case.operation == "ptrlife":
        return render_pl(case, n)
    if case.operation == "ptresc":
        return render_pe(case, n)
    if case.operation == "ptralias":
        return render_pa(case, n)
    if case.operation == "loopit":
        return render_li(case, n)
    if case.operation == "strops":
        return render_so(case, n)
    if case.operation == "ints":
        return render_in(case, n)
    if case.operation == "tree":
        return render_tr(case, n)
    if case.operation == "derefref":
        return render_dr(case, n)
    if case.operation == "vecitem":
        return render_vi(case, n)
    if case.operation == "stdops":
        return render_sd(case, n)
    if case.operation == "failop":
        return render_fo(case, n)
    if case.operation == "nest":
        return render_ne(case, n)
    if case.operation == "clean":
        return render_cl(case, n)
    if case.operation == "bindref":
        return render_br(case, n)
    if case.operation == "dormant":
        return render_dz(case, n)
    if case.operation == "lang":
        return render_lang(case, n)
    why = applicable(case)
    if why:
        raise NotApplicable(why)
    T = value_spec(case.value)
    S = shape_spec(case, T, n)
    empty = case.shape == "empty"
    tt = S.root_type if empty else T.type
    sc = f"sc_{case.value}" if not empty else None

    def score(expr: str) -> str:
        return f"({expr}).v()" if empty else f"{sc}({expr})"

    whole = case.designator == "whole"
    # The object the operation acts on, and its type and replacement.
    if whole:
        x_type, x_v1, x_v0 = S.root_type, S.make_root, None
        x_path = "s"
        x_score = lambda e: score(subst_root(S.target, e))  # noqa: E731
    else:
        x_type, x_path = tt, S.target
        x_v1 = S.make_root if empty else T.v1
        x_v0 = S.make_root if empty else T.v0
        x_score = score
    if x_v1 is None and case.operation in ("construct", "relocate_dst",
                                           "assign"):
        raise NotApplicable("no replacement value")
    if case.operation in ("relocate_src",) and whole and S.make_root is None:
        raise NotApplicable("no whole-root value of this shape")

    def op_on(P: str, by_name: str | None) -> list[str]:
        o = case.operation
        if o == "take":
            return [f"auto n_ = std::take_at({P});", f"r = r + {x_score('n_')};"]
        if o == "destroy":
            return [f"std::destroy_at({P});"]
        if o == "construct":  # into storage this helper just ended
            return [f"std::destroy_at({P});",
                    f"std::construct_at({P}, {x_v1});"]
        if o == "relocate_src":
            init = x_v1 if x_v1 else x_v0
            return [f"mut {x_type} d_ = {init};", "std::destroy_at(&d_);",
                    f"std::relocate_at(&d_, {P});", f"r = r + {x_score('d_')};"]
        if o == "relocate_dst":
            return [f"mut {x_type} d_ = {x_v1};", f"std::destroy_at({P});",
                    f"std::relocate_at({P}, &d_);",
                    f"std::construct_at(&d_, {x_v1});"]
        if o == "move_whole":
            return ["auto m_ = std::move(s);",
                    f"r = r + {score(subst_root(S.target, 'm_'))};"]
        if o == "move_field":
            src = by_name
            return [f"auto m_ = std::move({src});", f"r = r + {x_score('m_')};"]
        if o == "assign":
            return [f"{by_name} = {x_v1};" if by_name else f"*{P} = {x_v1};"]
        if o == "none":
            return []
        raise AssertionError(o)

    decls: list[str] = []
    if T.decls and not empty:
        decls.append(T.decls)
    if not empty:
        decls.append(f"constexpr int {sc}({T.type}& x) {{ {T.score} }}")
    pre: list[str] = []
    if T.anchors:
        pre += ["mut int[2] anchor = {3, 4};"]
    if case.designator == "elem_rt":
        pre.append(f"mut uint64_t i = {0 if case.shape == 'array1' else 1}u64;")
    pre += S.init
    body: list[str] = []
    older = f"mut {x_type}* p = &{x_path};"
    d = case.designator
    ops_text = ""
    if d == "direct":
        if case.later in ("older", "older_ref"):
            body.append(older)
        body += op_on(f"&{x_path}", x_path)
    elif d == "refparam":
        fn = f"op_{n}"
        inner = op_on("&x", "x")
        ret = "r" if any("r = r" in l for l in inner) else None
        decls.append(f"constexpr int {fn}(mut {x_type}& x) {{ mut int r = 0; "
                     f"unsafe {{ {' '.join(inner)} }} return r; }}")
        if case.operation == "move_whole":
            raise NotApplicable("a reference parameter cannot move the root")
        if case.timing == "before":
            body.append(older)
        body.append(f"r = r + {fn}({x_path});")
        if case.timing == "after":
            body.append(older)
    elif d == "this":
        if case.operation == "move_whole":
            raise NotApplicable("this cannot move the root")
        member = x_path[2:] if x_path.startswith("s.") else None
        where = "this" if (whole or empty or member is None) else \
            f"&this.{member}"
        if whole or empty:
            raise NotApplicable("this designates the root, not a value")
        inner = op_on(where, f"this.{member}")
        ops_text = (f"constexpr int op() mut {{ mut int r = 0; "
                    f"unsafe {{ {' '.join(inner)} }} return r; }}")
        if case.timing == "before":
            body.append(older)
        body.append("r = r + s.op();")
        if case.timing == "after":
            body.append(older)
    else:
        if case.timing == "before":
            body.append(older)
            body += op_on("p", None)
        else:
            body += op_on(f"&{x_path}", None)
            body.append(older)
    n_ops = len(body)
    later = case.later
    if later == "read":
        body.append(f"r = r + {score(S.target)};")
    elif later == "write":
        if empty:
            raise NotApplicable("an empty record has nothing to write")
        body += [f"{S.target} = {T.v1};", f"r = r + {score(S.target)};"]
    elif later == "reconstruct":
        v = S.make_root if empty else T.v1
        body += [f"std::construct_at(&{S.target}, {v});",
                 f"r = r + {score(S.target)};"]
    elif later == "sibling":
        body.append(f"r = r + {score(S.sibling)};")
    elif later in ("older", "older_ref"):
        e = "*p" if not whole else subst_root(S.target, "*p")
        if later == "older":  # copy the value out, then score the copy
            body += [f"auto v_ = {e};", f"r = r + {score('v_')};"]
        else:  # score it in place: a reference formed from the pointer
            body.append(f"r = r + {score(e)};")
    elif later == "fresh":
        body += [f"mut {tt}* q_ = &{S.target};", "auto v_ = *q_;",
                 f"r = r + {score('v_')};"]
    elif later == "scope_exit":
        pass
    decls += [d_.replace("OPS", ops_text) for d_ in S.decls]
    if case.scope != "function":
        ops = [f"p = &{x_path};" if b == older else b for b in body[:n_ops]]
        rest = body[n_ops:]
        outer_v = S.make_root if empty else T.v0
        outer = [f"mut {tt} outer_ = {outer_v};", f"mut {tt}* p = &outer_;"]
        keep = [x for x in pre if x not in S.init]
        inner = S.init + ["unsafe {"] + ["  " + o for o in ops] + ["}"]
        if case.scope == "block":
            middle = ["{"] + ["  " + x for x in inner] + ["}"]
        elif case.scope == "break":
            middle = ["while (true) {"] + ["  " + x for x in inner] + \
                ["  break;", "}"]
        elif case.scope == "continue":
            middle = ["mut int k_ = 0;", "while (k_ < 1) {", "  k_ = k_ + 1;"] \
                + ["  " + x for x in inner] + ["  continue;", "}"]
        else:  # return: the root lives in a callee that returns
            fn = f"sx_{n}"
            own = [x for x in keep if x.startswith("mut uint64_t i")]
            keep = [x for x in keep if x not in own]
            decls.append(f"constexpr int {fn}(mut {tt}*& p) {{\n  "
                         "mut int r = 0;\n  " + "\n  ".join(own + inner)
                         + "\n  return r;\n}")
            middle = [f"r = r + {fn}(p);"]
        helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  "
                  + "\n  ".join(keep + outer + middle) + "\n  unsafe {\n    "
                  + "\n    ".join(rest) + "\n  }\n  return r;\n}")
        return decls, helper
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  "
              + "\n  ".join(pre) + "\n  unsafe {\n    "
              + "\n    ".join(body) + "\n  }\n  return r;\n}")
    return decls, helper


# ------------------------------------------------------ two-object cases
#
# Two records of one class, each with a field that needs cleanup, interact
# through raw pointers (relocate, take, swap, ...), then both are used or
# left to their scope exit. Keys reuse the Case fields:
#   pair_<place>/<value>/<record>/before/<interaction>/<use>/function

PAIR_PLACES = ["pair_local", "pair_outer", "pair_array", "pair_heap"]
PAIR_VALUES = ["string", "vector", "owner", "i32", "f32", "f64", "enum",
               "payload", "string_view", "pointer", "pointer_cmp"]
PAIR_RECORDS = ["rec1", "rec2", "nested"]
PAIR_OPS = ["pair_relocate", "pair_take", "pair_swap", "pair_back",
            "pair_moveconstruct"]
PAIR_USES = ["both", "src_dead", "scope_exit", "scope_dead"]
# After these the source object is dead until reconstructed.
PAIR_KILLS = {"pair_relocate", "pair_take"}


def pair_cases() -> list[Case]:
    return [Case(pl, v, r, "before", o, u)
            for pl, v, r, o, u in itertools.product(
                PAIR_PLACES, PAIR_VALUES, PAIR_RECORDS, PAIR_OPS, PAIR_USES)]


def render_pair(case: Case, n: int) -> tuple[list[str], str]:
    if case.operation not in PAIR_KILLS and case.later == "scope_dead":
        raise NotApplicable("nothing is dead at the scope exit")
    if case.operation == "pair_moveconstruct":
        # GTI rejects these (GTI-S2018): a moved-from source cannot be read
        # again, and a heap object behind a unique_ptr cannot be moved out.
        if case.later in ("both", "src_dead"):
            raise NotApplicable("reads the moved-from source")
        if case.shape == "pair_heap":
            raise NotApplicable("moves out of a heap object")
    T = value_spec(case.value)
    t, mv, sc = T.type, "std::move", f"sc_{case.value}"
    decls = [T.decls] if T.decls else []
    decls.append(f"constexpr int {sc}({t}& x) {{ {T.score} }}")
    C = f"Pc_{n}"
    z = " = nullptr" if t.endswith("*") else ""
    if case.designator == "rec1":
        decls.append(f"export class {C} {{ public: mut {t} f{z}; "
                     f"constexpr {C}({t} f) : f({mv}(f)) {{}} }};")
        mk = lambda v: f"{C}({v})"  # noqa: E731
        fld = "f"
    elif case.designator == "rec2":
        decls.append(f"export class {C} {{ public: mut {t} f{z}; mut int k = 3; "
                     f"constexpr {C}({t} f) : f({mv}(f)) {{}} }};")
        mk = lambda v: f"{C}({v})"  # noqa: E731
        fld = "f"
    else:
        I = f"Pi_{n}"
        decls.append(f"export class {I} {{ public: mut {t} f{z}; "
                     f"constexpr {I}({t} f) : f({mv}(f)) {{}} }};")
        decls.append(f"export class {C} {{ public: mut {I} i; mut int k = 3; "
                     f"constexpr {C}({I} i) : i({mv}(i)) {{}} }};")
        mk = lambda v: f"{C}({I}({v}))"  # noqa: E731
        fld = "i.f"
    pl = case.shape
    if pl == "pair_local":
        init = [f"mut {C} a = {mk(T.v0)};", f"mut {C} b = {mk(T.v1)};"]
        A, B = "a", "b"
    elif pl == "pair_outer":
        O = f"Po_{n}"
        decls.append(f"export class {O} {{ public: mut {C} a; mut {C} b; "
                     f"constexpr {O}({C} a, {C} b) : a({mv}(a)), "
                     f"b({mv}(b)) {{}} }};")
        init = [f"mut {O} x{{{mk(T.v0)}, {mk(T.v1)}}};"]
        A, B = "x.a", "x.b"
    elif pl == "pair_array":
        init = [f"mut {C}[2] x = {{{mk(T.v0)}, {mk(T.v1)}}};"]
        A, B = "x[0]", "x[1]"
    else:
        init = [f"mut std::unique_ptr<{C}> ua = std::make_unique<{C}>("
                f"{mk(T.v0)});",
                f"mut std::unique_ptr<{C}> ub = std::make_unique<{C}>("
                f"{mk(T.v1)});"]
        A, B = "(*ua)", "(*ub)"
    if T.anchors:
        init = ["mut int[2] anchor = {3, 4};"] + init
    # Address the objects directly: a raw pointer to a whole record held in
    # a local is outside the interpreter's profile, so it would mask
    # everything behind it.
    pa, pb = f"&{A}", f"&{B}"
    body: list[str] = []
    o = case.operation
    if o == "pair_relocate":
        body += [f"std::destroy_at({pb});", f"std::relocate_at({pb}, {pa});"]
    elif o == "pair_take":
        body += [f"std::destroy_at({pb});",
                 f"std::construct_at({pb}, std::take_at({pa}));"]
    elif o == "pair_swap":
        body += [f"auto t_ = std::take_at({pa});", f"std::relocate_at({pa}, {pb});",
                 f"std::construct_at({pb}, std::move(t_));"]
    elif o == "pair_back":
        body += [f"std::destroy_at({pb});", f"std::relocate_at({pb}, {pa});",
                 f"std::relocate_at({pa}, {pb});",
                 f"std::construct_at({pb}, {mk(T.v1)});"]
    else:  # pair_moveconstruct: the source stays live, moved from
        body += [f"std::destroy_at({pb});",
                 f"std::construct_at({pb}, std::move({A}));"]
    dead = o in PAIR_KILLS
    u = case.later
    score_a = f"r = r + {sc}({A}.{fld});"
    score_b = f"r = r + 10 * {sc}({B}.{fld});"
    if u == "both":
        if dead:
            body.append(f"std::construct_at({pa}, {mk(T.v1)});")
        body += [score_a, score_b]
    elif u == "src_dead":
        body += [score_a, score_b]
    elif u == "scope_exit":
        if dead:
            body.append(f"std::construct_at({pa}, {mk(T.v1)});")
        body.append(score_b)
    else:  # scope_dead: the source is left dead at its scope exit
        body.append(score_b)
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  "
              + "\n  ".join(init) + "\n  unsafe {\n    "
              + "\n    ".join(body) + "\n  }\n  return r;\n}")
    return decls, helper


# ------------------------------------------------------- ordinary code
#
# Plain assignment and value passing at every place and value type, with no
# lifetime operation: the code most programs consist of. Keys:
#   <shape>/<value>/<form>/before/ordinary/read/function

ORDINARY_FORMS = ["assign", "move_assign", "compound", "loop_reassign",
                  "pass_value", "pass_move", "return_value", "self_assign",
                  "moved_reassign", "root_moved_reassign",
                  "part_moved_reassign"]
# Forms that assign to a value, or a record, after moving it or part of it
# out. The interpreter refuses these on main, though the language allows
# them, so native success in them is its own class.
MOVED_FROM_FORMS = {"pass_move", "moved_reassign", "root_moved_reassign",
                    "part_moved_reassign"}
ORDINARY_SHAPES = [s for s in SHAPES if s != "empty"]
COMPOUND = {"i8": "int8_t(2)", "i32": "2", "u64": "2u64", "f32": "float(2.0)",
            "f64": "2.0", "string": 'std::string("x")'}


def ordinary_cases() -> list[Case]:
    return [Case(sh, v, f, "before", "ordinary", "read")
            for sh, v, f in itertools.product(ORDINARY_SHAPES, VALUES,
                                               ORDINARY_FORMS)]


def render_ordinary(case: Case, n: int) -> tuple[list[str], str]:
    T = value_spec(case.value)
    S = shape_spec(Case(case.shape, case.value, "direct", "before", "none",
                        "read"), T, n)
    t, x, sc = T.type, S.target, f"sc_{case.value}"
    form = case.designator
    copyable = case.value not in NOT_COPYABLE
    decls = [T.decls] if T.decls else []
    decls.append(f"constexpr int {sc}({t}& x) {{ {T.score} }}")
    decls += [d.replace("OPS", "") for d in S.decls]
    pre = ["mut int[2] anchor = {3, 4};"] if T.anchors \
        else []
    pre += S.init
    body: list[str] = []
    if form == "assign":
        body.append(f"{x} = {T.v1};")
    elif form == "move_assign":
        body += [f"mut {t} m_ = {T.v1};", f"{x} = std::move(m_);"]
    elif form == "compound":
        if case.value not in COMPOUND:
            raise NotApplicable("no compound assignment for this type")
        body += [f"{x} += {COMPOUND[case.value]};",
                 f"{x} += {COMPOUND[case.value]};"]
    elif form == "loop_reassign":
        body.append(f"for (mut int k_ = 0; k_ < 3; k_++) {{ if (k_ == 1) "
                    f"{{ {x} = {T.v0}; }} else {{ {x} = {T.v1}; }} "
                    f"r = r + {sc}({x}); }}")
    elif form == "pass_value":
        decls.append(f"constexpr int pv_{n}(mut {t} v) {{ return {sc}(v); }}")
        if copyable:
            body.append(f"r = r + pv_{n}({x});")
        else:
            body.append(f"r = r + pv_{n}({x}.clone());" if case.value != "owner"
                        else f"r = r + pv_{n}(std::make_unique<int>(*{x}));")
    elif form == "pass_move":
        decls.append(f"constexpr int pm_{n}(mut {t} v) {{ return {sc}(v); }}")
        body += [f"r = r + pm_{n}(std::move({x}));", f"{x} = {T.v1};"]
    elif form == "return_value":
        if T.anchors:
            raise NotApplicable("the pointer values name the helper's locals")
        decls.append(f"constexpr {t} rv_{n}(int k) {{ if (k == 0) "
                     f"{{ return {T.v0}; }} return {T.v1}; }}")
        body += [f"{x} = rv_{n}(1);", f"r = r + {sc}({x});",
                 f"{x} = rv_{n}(0);"]
    elif form == "moved_reassign":
        body += [f"auto y_ = std::move({x});", f"r = r + {sc}(y_);",
                 f"{x} = {T.v1};"]
    elif form in ("root_moved_reassign", "part_moved_reassign"):
        if not S.record or S.make_root is None or not x.startswith("s."):
            raise NotApplicable("needs a record root with a field target")
        moved = "s" if form == "root_moved_reassign" else x
        body += [f"auto y_ = std::move({moved});", f"s = {S.make_root};"]
    elif form == "self_assign":
        if not copyable:
            raise NotApplicable("a non-copyable value cannot be copied")
        body += [f"mut {t} c_ = {x};", f"{x} = {T.v1};", f"{x} = c_;"]
    else:
        raise AssertionError(form)
    body.append(f"r = r + {sc}({x});")
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  "
              + "\n  ".join(pre + body) + "\n  return r;\n}")
    return decls, helper


# ------------------------------------------------------- heap classes
#
# A user class on the heap, through std::make_unique, holding a field of
# each value type, then ordinary use of it. Keys:
#   <layout>/<value>/<op>/before/heapclass/read/function

# heap_ctor builds its field inside the constructor from an int argument.
HEAP_LAYOUTS = ["heap_one", "heap_two", "heap_nested", "heap_ctor"]
HEAP_OPS = ["read", "write", "reassign_obj", "replace_ptr", "move_ptr",
            "move_ptr_reassign", "pass_ptr", "scope_unread", "field_move",
            "field_move_only", "field_move_sibling"]
# Ops that move a field out of the heap object: then reassign it, use
# nothing more, or read a sibling member.
HEAP_PARTIAL_MOVES = {"field_move", "field_move_only", "field_move_sibling"}


def heap_cases() -> list[Case]:
    return [Case(lay, v, op, "before", "heapclass", "read")
            for lay, v, op in itertools.product(HEAP_LAYOUTS, VALUES,
                                                HEAP_OPS)]


def render_heap(case: Case, n: int) -> tuple[list[str], str]:
    T = value_spec(case.value)
    if T.anchors:
        raise NotApplicable("the pointer values name the helper's locals")
    t, sc, op = T.type, f"sc_{case.value}", case.designator
    decls = [T.decls] if T.decls else []
    decls.append(f"constexpr int {sc}({t}& x) {{ {T.score} }}")
    C = f"H_{n}"
    if case.shape == "heap_one":
        decls.append(f"export class {C} {{ public: mut {t} f; mut int k; "
                     f"constexpr {C}({t} f, int k) : f(std::move(f)), k(k) "
                     f"{{}} }};")
        mk = lambda v: f"std::make_unique<{C}>({v}, 3)"
        whole = lambda v: f"{C}({v}, 3)"
        path, sibling = "f", "k"
    elif case.shape == "heap_two":
        decls.append(f"export class {C} {{ public: mut {t} f; mut {t} g; "
                     f"constexpr {C}({t} f, {t} g) : f(std::move(f)), "
                     f"g(std::move(g)) {{}} }};")
        mk = lambda v: f"std::make_unique<{C}>({v}, {T.v1})"
        whole = lambda v: f"{C}({v}, {T.v1})"
        path, sibling = "f", None
    elif case.shape == "heap_ctor":
        # A string built from a literal, as the reduced crash has it.
        init = 'std::string("ab")' if case.value == "string" else T.v0
        decls.append(f"export class {C} {{ public: mut {t} f; mut int v; "
                     f"constexpr {C}(int v) : f({init}), v(v) {{}} }};")
        mk = lambda v: f"std::make_unique<{C}>({40 if v == T.v0 else 41})"
        whole = lambda v: f"{C}({40 if v == T.v0 else 41})"
        path, sibling = "f", "v"
    else:
        I = f"HI_{n}"
        decls.append(f"export class {I} {{ public: mut {t} f; "
                     f"constexpr {I}({t} f) : f(std::move(f)) {{}} }};")
        decls.append(f"export class {C} {{ public: mut {I} i; mut int k; "
                     f"constexpr {C}({I} i, int k) : i(std::move(i)), k(k) "
                     f"{{}} }};")
        mk = lambda v: f"std::make_unique<{C}>({I}({v}), 3)"
        whole = lambda v: f"{C}({I}({v}), 3)"
        path, sibling = "i.f", "k"
    body = [f"mut std::unique_ptr<{C}> p = {mk(T.v0)};"]
    if op == "read":
        body.append(f"r = r + {sc}(p->{path});")
    elif op == "write":
        body += [f"p->{path} = {T.v1};", f"r = r + {sc}(p->{path});"]
    elif op == "reassign_obj":
        body += [f"*p = {whole(T.v1)};", f"r = r + {sc}(p->{path});"]
    elif op == "replace_ptr":
        body += [f"p = {mk(T.v1)};", f"r = r + {sc}(p->{path});"]
    elif op == "move_ptr":
        body += ["auto q = std::move(p);", f"r = r + {sc}(q->{path});"]
    elif op == "move_ptr_reassign":
        body += ["auto q = std::move(p);", f"p = {mk(T.v1)};",
                 f"r = r + {sc}(q->{path}) + {sc}(p->{path});"]
    elif op == "pass_ptr":
        decls.append(f"constexpr int hp_{n}(std::unique_ptr<{C}> q) "
                     f"{{ return {sc}(q->{path}); }}")
        body.append(f"r = r + hp_{n}(std::move(p));")
    elif op == "scope_unread":
        body = ["{", f"  mut std::unique_ptr<{C}> q = {mk(T.v0)};", "}"]
    elif op == "field_move":
        body += [f"auto y_ = std::move(p->{path});", f"r = r + {sc}(y_);",
                 f"p->{path} = {T.v1};", f"r = r + {sc}(p->{path});"]
    elif op == "field_move_only":
        body += [f"auto y_ = std::move(p->{path});", f"r = r + {sc}(y_);"]
    elif op == "field_move_sibling":
        read = f"r = r + p->{sibling};" if sibling else \
            f"r = r + {sc}(p->g);"
        body += [f"auto y_ = std::move(p->{path});", f"r = r + {sc}(y_);",
                 read]
    else:
        raise AssertionError(op)
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  "
              + "\n  ".join(body) + "\n  return r;\n}")
    return decls, helper


# ------------------------------------------------- declared in the loop
#
# Each value is declared inside a loop body, so every iteration constructs
# and destroys it again, then read through a reference or a method, then
# moved, reassigned or left alone, with iteration 1 doing something
# different from the others. timing "once" is the same body without the
# loop. Keys:  <shape>/<value>/<act>/<loop|once>/loopbody/<ref|method>

LOOP_SHAPES = ["lb_local", "lb_default", "lb_array", "lb_nested",
               "lb_array_rec", "lb_rec_array", "lb_rec", "lb_rec_default"]
LOOP_VALUES = [v for v in VALUES if v not in ("pointer", "pointer_cmp")] \
    + ["string_lit"]
LOOP_ACTS = ["none", "reassign_k1", "reassign_other", "move_k1",
             "move_reassign_k1", "move_root_k1"]
LOOP_TIMINGS = ["loop", "once"]
LOOP_READS = ["ref", "method"]
# Default construction of a value: `T x{}`, where the type has one.
DEFAULTABLE = {"string", "string_lit", "vector", "owner"}
# The loop acts that assign to a moved-from value (see MOVED_FROM_FORMS).
LOOP_MOVED_FROM = {"move_reassign_k1"}


def loop_cases() -> list[Case]:
    return [Case(sh, v, act, tm, "loopbody", rd)
            for sh, v, act, tm, rd in itertools.product(
                LOOP_SHAPES, LOOP_VALUES, LOOP_ACTS, LOOP_TIMINGS,
                LOOP_READS)]


def render_loop(case: Case, n: int) -> tuple[list[str], str]:
    T = value_spec(case.value)
    t, sc, act, sh = T.type, f"sc_{case.value}", case.designator, case.shape
    decls = [T.decls] if T.decls else []
    decls.append(f"constexpr int {sc}({t}& x) {{ {T.score} }}")
    if case.later == "method":
        if case.value not in ("string", "string_lit", "vector",
                              "string_view"):
            raise NotApplicable("no method to read this type through")
        read = lambda x: f"r = r + int({x}.size());"
    else:
        read = lambda x: f"r = r + {sc}({x});"
    if sh in ("lb_default", "lb_rec_default") \
            and case.value not in DEFAULTABLE:
        raise NotApplicable("no default construction for this type")
    if sh in ("lb_default", "lb_rec_default") and case.value == "owner" \
            and act in ("none", "move_k1", "move_root_k1", "reassign_other"):
        raise NotApplicable("a default unique_ptr is empty until assigned")
    R = f"L_{n}"
    root = None
    if sh == "lb_local":
        init, x = [f"mut {t} x = {T.v0};"], "x"
    elif sh == "lb_default":
        init, x = [f"mut {t} x{{}};"], "x"
    elif sh == "lb_array":
        init, x, root = [f"mut {t}[2] a = {{{T.v0}, {T.v1}}};"], "a[1]", "a"
    elif sh == "lb_nested":
        init = [f"mut {t}[2][2] a = {{{{{T.v0}, {T.v1}}}, "
                f"{{{T.v1}, {T.v0}}}}};"]
        x, root = "a[1][0]", "a"
    elif sh == "lb_array_rec":
        decls.append(f"export class {R} {{ public: mut {t} f; "
                     f"constexpr {R}({t} f) : f(std::move(f)) {{}} }};")
        init, x, root = [f"mut {R}[2] a = {{{R}({T.v0}), {R}({T.v1})}};"], \
            "a[0].f", "a"
    elif sh == "lb_rec_array":
        decls.append(f"export class {R} {{ public: mut {t}[2] a; "
                     f"constexpr {R}({t} x, {t} y) : a({{std::move(x), "
                     f"std::move(y)}}) {{}} }};")
        init, x, root = [f"mut {R} s = {R}({T.v0}, {T.v1});"], "s.a[1]", "s"
    elif sh == "lb_rec":
        decls.append(f"export class {R} {{ public: mut {t} f; mut int k; "
                     f"constexpr {R}({t} f) : f(std::move(f)), k(3) {{}} }};")
        init, x, root = [f"mut {R} s = {R}({T.v0});"], "s.f", "s"
    elif sh == "lb_rec_default":
        decls.append(f"export class {R} {{ public: mut {t} f{{}}; "
                     f"mut int k = 3; constexpr {R}() {{}} }};")
        init, x, root = [f"mut {R} s{{}};"], "s.f", "s"
    else:
        raise AssertionError(sh)
    owner_default = sh in ("lb_default", "lb_rec_default") \
        and case.value == "owner"
    body = list(init)
    if owner_default:
        body.append(f"{x} = {T.v0};")
    body.append(read(x))
    k1 = "k_ == 1" if case.timing == "loop" else "true"
    other = "k_ != 1" if case.timing == "loop" else "true"
    if act == "none":
        pass
    elif act == "reassign_k1":
        body += [f"if ({k1}) {{ {x} = {T.v1}; }}", read(x)]
    elif act == "reassign_other":
        body += [f"if ({other}) {{ {x} = {T.v1}; }}", read(x)]
    elif act == "move_k1":
        body.append(f"if ({k1}) {{ auto y_ = std::move({x}); "
                    f"r = r + {sc}(y_); }}")
    elif act == "move_reassign_k1":
        body += [f"if ({k1}) {{ auto y_ = std::move({x}); "
                 f"r = r + {sc}(y_); {x} = {T.v1}; }}", read(x)]
    elif act == "move_root_k1":
        if root is None:
            raise NotApplicable("the value is its own root")
        body.append(f"if ({k1}) {{ auto y_ = std::move({root}); }}")
    else:
        raise AssertionError(act)
    inner = "\n    ".join(body)
    if case.timing == "loop":
        text = (f"for (mut int k_ = 0; k_ < 3; k_++) {{\n    {inner}\n  }}")
    else:
        text = "{\n    " + inner + "\n  }"
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  {text}\n"
              "  return r;\n}")
    return decls, helper


# ------------------------------------------------- phase 4 (b) value types
#
# Byte values, payload enums and views as addressed objects. Keys:
#   <place>/<value>/<act>/before/btypes/<direct|pointer>/function
# value bits_f32 / bits_f64: an exact float or double, read back through a
# digest of every bit (sign, NaN, infinity, exponent, mantissa).
# value pay: a four-variant payload enum, changed between variants.
# value view / ptr: a string_view or raw pointer read after its owner
# changes in a way that keeps it valid.

B_PLACES = ["b_local", "b_rec", "b_array", "b_nested", "b_array_rec",
            "b_rec_array", "b_vector", "b_heap", "b_loop"]
B_ACCESS = ["direct", "pointer"]
B_FLOATS = ["neg0", "nan", "inf", "neginf", "tenth", "third", "sub", "big"]
B_ACTS = {
    "bits_f32": [f"{k}_{op}" for k in B_FLOATS for op in ("store", "arith")],
    "bits_f64": [f"{k}_{op}" for k in B_FLOATS for op in ("store", "arith")],
    "pay": ["cycle", "move_change", "ref_set", "bind_change", "self_change",
            "hist_ntpn", "hist_mixed", "hist_tri", "hist_loop",
            "hist_ntpn_ptr", "hist_mixed_ptr", "hist_tri_ptr",
            "hist_loop_ptr"],
    "view": ["sibling_change", "repoint", "repoint_sibling",
             "owner_moved_other"],
    "ptr": ["owner_assign", "owner_whole", "vec_other", "heap_replace",
            "array_other"],
}
# The act that assigns to a moved-from payload (the known interpreter bug).
B_MOVED_FROM = {"move_change"}
# Arrays of raw pointers: the interpreter refuses them (failure 2, "requires
# the verified MIR execution profile"); native must give the program's value.
B_POINTER_ARRAYS = {"b_array", "b_nested", "b_rec_array"}
PROFILE_FAILURE = "requires the verified MIR execution profile"
# The phase 4 (b) value types: a native refusal of one is checked against
# the same helper compiled as an ordinary program.
B_TYPES = {"f32", "f64", "enum", "payload", "string_view", "pointer",
           "pointer_cmp",
           "bits_f32", "bits_f64", "pay", "view", "ptr"}

B_PRELUDE = {
    "bits_f64": (
        "constexpr double zero_f64() { return 0.0; }",
        "constexpr double pow2_f64(int n) { mut double m = 1.0; "
        "mut int i = 0; while (i < n) { m = m * 2.0; i = i + 1; } "
        "while (i > n) { m = m / 2.0; i = i - 1; } return m; }",
        "constexpr int dbits(double x) { if (x != x) { return 7777; } "
        "mut int h = 0; mut double m = x; "
        "if (m < 0.0 || (m == 0.0 && 1.0 / m < 0.0)) { h = 1; m = m * -1.0; } "
        "if (m == 0.0) { return h * 2 + 10; } "
        "if (m - m != m - m) { return h * 2 + 20; } "
        "mut int e = 0; while (m >= 2.0) { m = m / 2.0; e = e + 1; } "
        "while (m < 1.0) { m = m * 2.0; e = e - 1; } "
        "h = h * 5000 + e + 2500; m = m - 1.0; mut int i = 0; "
        "while (i < 52) { m = m * 2.0; mut int b = 0; "
        "if (m >= 1.0) { b = 1; m = m - 1.0; } "
        "h = (h * 3 + b) % 1000003; i = i + 1; } return h; }"),
    "bits_f32": (
        "constexpr float zero_f32() { return float(0); }",
        "constexpr float pow2_f32(int n) { mut float m = float(1); "
        "mut int i = 0; while (i < n) { m = m * float(2); i = i + 1; } "
        "while (i > n) { m = m / float(2); i = i - 1; } return m; }",
        "constexpr int fbits(float x) { if (x != x) { return 7777; } "
        "mut int h = 0; mut float m = x; float one = float(1); "
        "float two = float(2); float z = float(0); "
        "if (m < z || (m == z && one / m < z)) { h = 1; m = m * float(-1); } "
        "if (m == z) { return h * 2 + 10; } "
        "if (m - m != m - m) { return h * 2 + 20; } "
        "mut int e = 0; while (m >= two) { m = m / two; e = e + 1; } "
        "while (m < one) { m = m * two; e = e - 1; } "
        "h = h * 5000 + e + 2500; m = m - one; mut int i = 0; "
        "while (i < 23) { m = m * two; mut int b = 0; "
        "if (m >= one) { b = 1; m = m - one; } "
        "h = (h * 3 + b) % 1000003; i = i + 1; } return h; }"),
    "pay": (
        "export enum Pay4 { none, num(int n), text(std::string t), "
        "pair(std::string a, std::string b), "
        "tri(std::string a, std::string b, std::string c) };",
        "constexpr int psc(Pay4& p) { switch (p) { case Pay4::none: return 1; "
        "case Pay4::num(n): return n * 3; case Pay4::text(auto& t): "
        "return int(t.size()) + 100; case Pay4::pair(auto& a, auto& b): "
        "return int(a.size()) * 10 + int(b.size()) + 200; "
        "case Pay4::tri(auto& a, auto& b, auto& c): return int(a.size()) "
        "* 100 + int(b.size()) * 10 + int(c.size()) + 300; } }",
        "constexpr int peat(Pay4 p) { switch (std::move(p)) { "
        "case Pay4::none: return 2; case Pay4::num(n): return n; "
        "case Pay4::text(t): return int(t.size()) + 50; "
        "case Pay4::pair(a, b): return int(a.size()) + int(b.size()) + 70; "
        "case Pay4::tri(a, b, c): return int(a.size()) + int(b.size()) "
        "+ int(c.size()) + 90; } }",
        "constexpr void pset(mut Pay4& p, int k) { if (k == 0) { "
        "p = Pay4::none; } else { if (k == 1) { p = Pay4::num(k + 4); } "
        "else { if (k == 2) { p = Pay4::text(std::string(\"hello\")); } "
        "else { if (k == 3) { p = Pay4::pair(std::string(\"abc\"), "
        "std::string(\"de\")); } else { p = Pay4::tri(std::string(\"wxyz\"), "
        "std::string(\"uv\"), std::string(\"t\")); } } } } }"),
}


B_SHARED = {d for ds in B_PRELUDE.values() for d in ds}


def b_float_expr(kind: str, w: str) -> str:
    """An expression of the exact value; w is f32 or f64."""
    z = f"zero_{w}()"
    T = "float" if w == "f32" else "double"
    return {
        "neg0": f"{z} * {T}(-1)",
        "nan": f"{z} / {z}",
        "inf": f"{T}(1) / {z}",
        "neginf": f"{T}(-1) / {z}",
        "tenth": f"{T}(1) / {T}(10)",
        "third": f"{T}(1) / {T}(3)",
        # The smallest subnormal and the largest finite value, built by
        # exact power-of-two steps.
        "sub": ("pow2_f32(-149)" if w == "f32" else "pow2_f64(-1074)"),
        "big": ("(float(2) - pow2_f32(-23)) * pow2_f32(127)" if w == "f32"
                else "(2.0 - pow2_f64(-52)) * pow2_f64(1023)"),
    }[kind]


def b_cases() -> list[Case]:
    return [Case(pl, v, act, "before", "btypes", acc)
            for v, acts in B_ACTS.items()
            for pl, act, acc in itertools.product(B_PLACES, acts, B_ACCESS)]


def b_place(pl: str, t: str, v0: str, v1: str, n: int,
            decls: list[str]) -> tuple[list[str], str]:
    """Declare a place holding an object of type t; returns the
    declarations and the lvalue of the object."""
    R = f"B_{n}"
    mv = "std::move"
    z = " = nullptr" if t.endswith("*") else ""
    if pl in ("b_local", "b_loop"):
        return [f"mut {t} x = {v0};"], "x"
    if pl == "b_rec":
        decls.append(f"export class {R} {{ public: mut int k; mut {t} f{z}; "
                     f"mut std::string s; constexpr {R}({t} f) : k(3), "
                     f"f({mv}(f)), s(std::string(\"q\")) {{}} }};")
        return [f"mut {R} s = {R}({v0});"], "s.f"
    if pl == "b_array":
        return [f"mut {t}[2] a = {{{v1}, {v0}}};"], "a[1]"
    if pl == "b_nested":
        return [f"mut {t}[2][2] a = {{{{{v1}, {v1}}}, {{{v0}, {v1}}}}};"], \
            "a[1][0]"
    if pl == "b_array_rec":
        decls.append(f"export class {R} {{ public: mut {t} f{z}; mut int k; "
                     f"constexpr {R}({t} f) : f({mv}(f)), k(2) {{}} }};")
        return [f"mut {R}[2] a = {{{R}({v1}), {R}({v0})}};"], "a[1].f"
    if pl == "b_rec_array":
        decls.append(f"export class {R} {{ public: mut {t}[2] a; mut int k; "
                     f"constexpr {R}({t} x, {t} y) : a({{{mv}(x), {mv}(y)}}), "
                     f"k(2) {{}} }};")
        return [f"mut {R} s = {R}({v1}, {v0});"], "s.a[1]"
    if pl == "b_vector":
        return [f"mut std::vector<{t}> v{{}};", f"v.push_back({v1});",
                f"v.push_back({v0});"], "v[1]"
    if pl == "b_heap":
        decls.append(f"export class {R} {{ public: mut int k; mut {t} f{z}; "
                     f"constexpr {R}({t} f) : k(3), f({mv}(f)) {{}} }};")
        return [f"mut std::unique_ptr<{R}> u = std::make_unique<{R}>("
                f"{v0});"], "(*u).f"
    raise AssertionError(pl)


def render_b(case: Case, n: int) -> tuple[list[str], str]:
    pl, v, act, acc = case.shape, case.value, case.designator, case.later
    decls: list[str] = list(B_PRELUDE.get(v, ()))
    pre: list[str] = []
    if v in ("bits_f32", "bits_f64"):
        w = v[5:]
        t = "float" if w == "f32" else "double"
        dig = "fbits" if w == "f32" else "dbits"
        kind, op = act.rsplit("_", 1)
        v0, v1 = b_float_expr(kind, w), f"{t}(5)"
        init, x = b_place(pl, t, v0, v1, n, decls)
        ops = []
        if op == "arith":
            ops.append(f"X = X * {t}(3) + {b_float_expr('tenth', w)};")
        ops.append(f"r = r + {dig}(X);")
    elif v == "pay":
        t = "Pay4"
        v0 = 'Pay4::text(std::string("xyz"))'
        v1 = "Pay4::num(2)"
        init, x = b_place(pl, t, v0, v1, n, decls)
        if act == "cycle":
            ops = ["r = r + psc(X);"]
            for e in ("Pay4::none", "Pay4::num(4)",
                      'Pay4::pair(std::string("abc"), std::string("de"))',
                      'Pay4::text(std::string("hello"))', "Pay4::num(9)"):
                ops += [f"X = {e};", "r = r + psc(X);"]
        elif act == "move_change":
            ops = ["auto y_ = std::move(X);", "r = r + peat(std::move(y_));",
                   'X = Pay4::pair(std::string("ab"), std::string("c"));',
                   "r = r + psc(X);"]
        elif act == "ref_set":
            ops = []
            for k in (3, 0, 2, 1):
                ops += [f"pset(X, {k});", "r = r + psc(X);"]
        elif act == "bind_change":
            ops = ["switch (X) { case Pay4::text(auto& s): "
                   "r = r + int(s.size()); break; "
                   "default: r = r + 1; break; }",
                   "X = Pay4::num(6);",
                   "switch (X) { case Pay4::num(q): r = r + q; break; "
                   "default: r = r + 2; break; }"]
        elif act.startswith("hist_"):
            # Long variant histories (the pair-payload charge bug needed
            # none -> text -> pair -> none through a reference), each step
            # by direct assignment (d), the `mut&` setter (r) or a raw
            # pointer (p), over payloads of one, two and three strings.
            V = {0: "Pay4::none", 1: "Pay4::num(5)",
                 2: 'Pay4::text(std::string("hello"))',
                 3: 'Pay4::pair(std::string("abc"), std::string("de"))',
                 4: 'Pay4::tri(std::string("wxyz"), std::string("uv"), '
                    'std::string("t"))'}
            steps = {"hist_ntpn": [(0, "r"), (2, "r"), (3, "r"), (0, "r"),
                                   (3, "d"), (2, "p"), (0, "r")],
                     "hist_mixed": [(2, "d"), (3, "r"), (4, "p"), (1, "d"),
                                    (3, "p"), (2, "r"), (4, "d"), (0, "p")],
                     "hist_tri": [(4, "r"), (0, "d"), (4, "p"), (3, "r"),
                                  (2, "d"), (4, "r"), (0, "r")],
                     "hist_loop": []}[act.removesuffix("_ptr")]
            # A raw pointer to a payload is an open (c) row, so each
            # history also runs with its pointer steps taken by reference.
            if not act.endswith("_ptr"):
                steps = [(k, "r" if how == "p" else how) for k, how in steps]
            ops = []
            for k, how in steps:
                if how == "d":
                    ops.append(f"X = {V[k]};")
                elif how == "r":
                    ops.append(f"pset(X, {k});")
                else:
                    ops.append(f"{{ mut Pay4* q_ = &X; *q_ = {V[k]}; }}")
                ops.append("r = r + psc(X);")
            if act.startswith("hist_loop"):
                via = ("{ mut Pay4* q_ = &X; *q_ = Pay4::pair("
                       "std::string(\"ab\"), std::string(\"c\")); }"
                       if act.endswith("_ptr") else "pset(X, 3);")
                ops = ["mut int j_ = 0;",
                       "while (j_ < 6) { pset(X, (j_ * 3 + 2) % 5); "
                       "r = r + psc(X); " + via + " "
                       "r = r + psc(X); pset(X, (j_ + 4) % 5); "
                       "r = r + psc(X); j_ = j_ + 1; }"]
        else:  # self_change: the new variant is computed from the old
            if pl == "b_heap" and acc == "direct":
                # GTI-S2017: reading *h inside the assignment to *h keeps a
                # borrow of the heap value alive across the mutable store.
                raise NotApplicable("GTI rejects assigning *h from a call "
                                    "that reads *h (S2017)")
            ops = ["X = Pay4::num(psc(X));", "r = r + psc(X);",
                   'X = Pay4::text(std::string("abcdefg"));',
                   "X = Pay4::num(psc(X) - 100);", "r = r + psc(X);"]
    elif v == "view":
        if acc == "direct" and act in ("repoint", "repoint_sibling") and pl in (
                "b_array", "b_nested", "b_array_rec", "b_rec_array"):
            # GTI-S2017: the borrow checker tracks an array's elements as
            # one place, so the view still stored in the other element
            # keeps the changed owner frozen.
            raise NotApplicable("GTI rejects changing the owner of a view "
                                "held in a sibling array element (S2017)")
        # A live view freezes its owner, so the owners that change here are
        # disjoint from what the view borrows: a sibling field of the
        # owning record, or another string the view is repointed to after
        # that string changed.
        t = "std::string_view"
        O = f"Bo_{n}"
        decls.append(f"export class {O} {{ public: mut std::string s; "
                     f"mut int k; mut std::string t; constexpr {O}() : "
                     f"s(std::string(\"abcd\")), k(1), "
                     f"t(std::string(\"z\")) {{}} }};")
        pre = [f"mut {O} o1 = {O}();",
               'mut std::string o2 = std::string("xy");',
               'std::string o3 = std::string("pqrst");']
        init, x = b_place(pl, t, "o1.s.view()", "o3.view()", n, decls)
        ops = ["r = r + int(X.size());"]
        if act == "sibling_change":
            ops += ["o1.k = 7;", 'o1.t = std::string("zzzz");']
        elif act == "repoint":
            ops += ['o2 = std::string("longer string");', "X = o2.view();"]
        elif act == "repoint_sibling":
            ops += ['o1.t = std::string("tuvw");', "X = o1.t.view();"]
        else:  # owner_moved_other: an unrelated owner moved away
            ops += ["auto m_ = std::move(o2);", "r = r + int(m_.size());"]
        ops += ["r = r + 10 * int(X.size()) + int(X.substr(1, 2).size());"]
    else:  # ptr
        t = "int*"
        O = f"Bo_{n}"
        decls.append(f"export class {O} {{ public: mut int a; mut int b; "
                     f"constexpr {O}(int a, int b) : a(a), b(b) {{}} }};")
        if act == "owner_assign":
            pre, v0 = ["mut int o1 = 3;", "mut int o2 = 4;"], "&o1"
            change = "o1 = 9;"
        elif act == "owner_whole":
            pre, v0 = [f"mut {O} o1 = {O}(3, 5);", "mut int o2 = 4;"], "&o1.b"
            change = f"o1 = {O}(8, 11);"
        elif act == "vec_other":
            pre = ["mut std::vector<int> vo{};", "vo.push_back(3);",
                   "vo.push_back(5);", "mut int o2 = 4;"]
            v0 = "&vo[0]"
            change = "vo[1] = 12; vo[0] = vo[0] + 1;"
        elif act == "heap_replace":
            pre = [f"mut std::unique_ptr<{O}> ho = std::make_unique<{O}>(3, 5);",
                   "mut int o2 = 4;"]
            v0 = "&(*ho).a"
            change = f"*ho = {O}(13, 2);"
        else:  # array_other
            pre = ["mut int[3] ao = {3, 5, 7};", "mut int o2 = 4;"]
            v0 = "&ao[2]"
            change = "ao[1] = 1; ao[2] = ao[2] * 2;"
        init, x = b_place(pl, t, v0, "&o2", n, decls)
        ops = ["r = r + *X;", change, "r = r + 10 * *X;"]
    X = "(*p_)" if acc == "pointer" else x
    body = list(pre) + init
    if acc == "pointer":
        body.append(f"mut {t}* p_ = &{x};")
    body += [o.replace("X", X) for o in ops]
    if acc == "pointer" or v == "ptr" or act.startswith("hist_"):
        # Everything after the declarations goes through raw pointers.
        k = len(pre) + len(init)
        rest = body[k:]
        body = body[:k] + ["unsafe {"] + ["  " + s for s in rest] + ["}"]
    inner = "\n    ".join(body)
    if pl == "b_loop":
        text = f"for (mut int k_ = 0; k_ < 3; k_++) {{\n    {inner}\n  }}"
    else:
        text = "{\n    " + inner + "\n  }"
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  {text}\n"
              "  return r;\n}")
    return decls, helper


# ------------------------------------------- pointer identity and arithmetic
#
# Raw pointers formed through a reference to an element, compared with and
# measured against pointers formed directly. Keys:
#   <place>/<form>/<op>/<const|dyn>/ptrid/<ref_first|ptr_first>/function

PI_PLACES = ["pi_arr", "pi_rec_arr", "pi_nested", "pi_rec_elem"]
PI_FORMS = ["ref_local", "ref_param", "ref_field", "direct"]
PI_OPS = ["eq_direct", "eq_arith", "ne_other", "diff", "plus_read",
          "minus_read", "write_after", "round_trip"]
PI_INDEX = ["const", "dyn"]
# ref_only: q, the base and the other element are formed through a
# reference too (a call returning &x), so no direct `&place` hides it.
PI_ORDER = ["ref_first", "ptr_first", "ref_only"]


def pi_cases() -> list[Case]:
    return [Case(pl, f, op, ix, "ptrid", od)
            for pl, f, op, ix, od in itertools.product(
                PI_PLACES, PI_FORMS, PI_OPS, PI_INDEX, PI_ORDER)]


def render_pi(case: Case, n: int) -> tuple[list[str], str]:
    pl, form, op, ix, order = (case.shape, case.value, case.designator,
                               case.timing, case.later)
    decls: list[str] = []
    R, J = f"Pr_{n}", f"Pj_{n}"
    if pl == "pi_arr":
        init, T = ["mut int[4] a = {1, 2, 3, 4};"], "int"
        el = lambda k: f"a[{k}]"  # noqa: E731
    elif pl == "pi_rec_arr":
        decls.append(f"export class {J} {{ public: mut int k = 7; "
                     f"mut int[4] v = {{1, 2, 3, 4}}; mut int z = 6; "
                     f"constexpr {J}() {{}} }};")
        init, T = [f"mut {J} s{{}};"], "int"
        el = lambda k: f"s.v[{k}]"  # noqa: E731
    elif pl == "pi_nested":
        init, T = ["mut int[2][4] a = {{1, 2, 3, 4}, {5, 6, 7, 8}};"], "int"
        el = lambda k: f"a[1][{k}]"  # noqa: E731
    else:
        decls.append(f"export class {R} {{ public: mut int a; mut int b; "
                     f"constexpr {R}(int x) : a(x), b(x * 2) {{}} }};")
        init, T = [f"mut {R}[4] a = {{{R}(1), {R}(2), {R}(3), {R}(4)}};"], R
        el = lambda k: f"a[{k}]"  # noqa: E731
    if form == "ref_field" and pl != "pi_rec_elem":
        raise NotApplicable("a field reference needs an array of records")
    rd = (lambda p: f"(*{p}).b") if T == R and form != "ref_field" \
        else (lambda p: f"*{p}")
    PT = "int" if form == "ref_field" else T
    i = "2" if ix == "const" else "i_"
    im1 = "1" if ix == "const" else "i_ - 1"
    if ix == "dyn":
        init.append("mut int i_ = 2;")
    # p: formed through a reference (or directly); q, base: directly.
    if form == "ref_field":
        target = f"{el(i)}.b"
        base_expr, other = None, f"&{el(im1)}.b"
        q_direct = f"&{el(i)}.b"
    else:
        target = el(i)
        base_expr, other = f"&{el(0)}", f"&{el(im1)}"
        q_direct = f"&{el(i)}"
    if order == "ref_only":
        if form == "direct":
            raise NotApplicable("ref_only forms every pointer by reference")
        decls.append(f"constexpr {PT}* ad_{n}(mut {PT}& x) {{ unsafe {{ "
                     f"return &x; }} }}")

        def viaref(e):
            return None if e is None else f"ad_{n}({e[1:]})"
        base_expr, other, q_direct = (viaref(base_expr), viaref(other),
                                      viaref(q_direct))
    if op in ("eq_arith", "diff", "order", "round_trip") \
            and base_expr is None:
        raise NotApplicable("no array of the field's type to measure in")
    if op == "eq_direct":
        q = q_direct
    elif op == "eq_arith":
        q = f"{base_expr} + {i}"
    elif op == "ne_other":
        q = other
    else:
        q = q_direct
    ops = {
        "eq_direct": ["if (p == q) { r = r + 1; } if (p != q) { r = r + 2; }"],
        "eq_arith": ["if (p == q) { r = r + 1; } if (p != q) { r = r + 2; }"],
        "ne_other": ["if (p == q) { r = r + 1; } if (p != q) { r = r + 2; }"],
        "diff": [f"mut {PT}* b_ = {base_expr};",
                 "r = r + int(p - b_) * 10 + int(q - b_);"],
        "plus_read": [f"mut {PT}* s_ = p + 1;", f"r = r + {rd('s_')};",
                      "if (s_ - 1 == q) { r = r + 100; }"],
        "minus_read": [f"mut {PT}* s_ = p - 1;", f"r = r + {rd('s_')};",
                       "if (s_ + 1 == q) { r = r + 100; }"],
        "write_after": [f"mut {PT}* s_ = p - 1;", f"{rd('s_')} = 9;",
                        f"r = r + {rd('q')} + 10 * {rd('(q - 1)')};"],
        "order": [f"mut {PT}* b_ = {base_expr};",
                  "if (b_ < p) { r = r + 1; } if (p <= q) { r = r + 10; } "
                  "if (p > b_) { r = r + 100; } if (q >= p) { r = r + 1000; }"],
        "round_trip": [f"mut {PT}* b_ = {base_expr};",
                       f"mut {PT}* s_ = b_ + int(p - b_);",
                       "if (s_ == p) { r = r + 1; }",
                       f"r = r + 10 * {rd('s_')};"],
    }[op]
    if form == "ref_field":
        ops = [o.replace("(*s_).b", "*s_").replace("(*q).b", "*q")
               .replace("(*(q - 1)).b", "*(q - 1)") for o in ops]
    if form == "ref_param":
        if order == "ref_first":
            raise NotApplicable("the parameter binds after q is formed")
        if op == "write_after" or op in ("diff", "order", "round_trip"):
            # The callee needs the base to measure from.
            pass
        fn = f"pf_{n}"
        args = f"mut {PT}& x, mut {PT}* q, mut {PT}* b0"
        decls.append(
            f"constexpr int {fn}({args}) {{ mut int r = 0; unsafe {{ "
            f"mut {PT}* p = &x; "
            + " ".join(o.replace(base_expr or "@@", "b0") for o in ops)
            + " } return r; }")
        b0 = base_expr or "nullptr"
        body = init + ["unsafe {", f"  mut {PT}* q = {q};",
                       f"  mut {PT}* b0_ = {b0};",
                       f"  r = r + {fn}({target}, q, b0_);", "}"]
    else:
        if form == "direct":
            if order == "ptr_first":
                raise NotApplicable("no reference to order against")
            mk = [f"mut {PT}* p = &{target};"]
        elif form == "ref_field":
            mk = [f"mut {R}& z = {el(i)};", "mut int* p = &z.b;"]
        else:
            mk = [f"mut {PT}& z = {target};", f"mut {PT}* p = &z;"]
        mq = [f"mut {PT}* q = {q};"]
        seq = mq + mk if order == "ptr_first" else mk + mq
        body = init + ["unsafe {"] + ["  " + x for x in seq + ops] + ["}"]
    inner = "\n  ".join(body)
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  {inner}\n"
              "  return r;\n}")
    return decls, helper


# ------------------------------------- payload fields bound by mut auto&
#
# A payload field bound by `mut auto&` in a switch and written directly or
# through one or two calls, at each field position of a three-field
# variant, for every scalar payload type and string. Keys:
#   <place>/<value>/<writer>/<pos1|pos2|pos3>/bindref/<once|history>/function

BR_PLACES = ["br_local", "br_rec", "br_array", "br_heap"]
BR_VALUES = ["i8", "i32", "u64", "bool", "char", "f32", "f64", "enum",
             "string"]
BR_WRITERS = ["direct", "call1", "call2", "inc", "inc_use"]
BR_POS = ["pos1", "pos2", "pos3"]
BR_KIND = ["once", "history"]


def br_cases() -> list[Case]:
    return [Case(pl, v, w, ps, "bindref", k)
            for pl, v, w, ps, k in itertools.product(
                BR_PLACES, BR_VALUES, BR_WRITERS, BR_POS, BR_KIND)]


def render_br(case: Case, n: int) -> tuple[list[str], str]:
    pl, v, w, ps, kind = (case.shape, case.value, case.designator,
                          case.timing, case.later)
    T = value_spec(v)
    t, sc = T.type, f"sc_{v}"
    E, C = f"Bk_{n}", f"Bc_{n}"
    decls = [T.decls] if T.decls else []
    decls.append(f"constexpr int {sc}({t}& x) {{ {T.score} }}")
    decls.append(f"export enum {E} {{ none, one({t} a), two({t} a, {t} b), "
                 f"tri({t} x, {t} y, {t} z) }};")
    decls.append(f"constexpr int rd_{n}({E}& p) {{ switch (p) {{ "
                 f"case {E}::none: return 1; "
                 f"case {E}::one(auto& a): return {sc}(a) + 7; "
                 f"case {E}::two(auto& a, auto& b): return {sc}(a) * 10 "
                 f"+ {sc}(b) + 50; "
                 f"case {E}::tri(auto& x, auto& y, auto& z): return "
                 f"{sc}(x) * 100 + {sc}(y) * 10 + {sc}(z); }} }}")
    decls.append(f"constexpr void w1_{n}(mut {t}& x) {{ x = {T.v1}; }}")
    decls.append(f"constexpr void w2_{n}(mut {t}& x) {{ w1_{n}(x); }}")
    # The field at position k is the last field of a k-field variant: a
    # reference binding after a `mut auto&` one is rejected (GTI-S2017,
    # "parent loan while an overlapping child reborrow may still be live").
    k = int(ps[-1])
    vname = {1: "one", 2: "two", 3: "tri"}[k]
    binds = ", ".join([f"auto& g{j}_" for j in range(1, k)] + ["mut auto& f_"])
    if w.startswith("inc") and v not in ("i8", "i32", "u64"):
        raise NotApplicable("++ needs an integer")
    write = {"direct": f"f_ = {T.v1};", "call1": f"w1_{n}(f_);",
             "call2": f"w2_{n}(f_);",
             # ++/-- through the payload binding, as statements and used.
             "inc": "++f_; f_--; f_++;",
             "inc_use": f"if ((f_++) > {t}(1)) {{ --f_; }} "
                        f"if ((--f_) < {t}(100)) {{ f_++; }}"}[w]
    decls.append(f"constexpr void bw_{n}(mut {E}& p) {{ switch (p) {{ "
                 f"case {E}::{vname}({binds}): {{ {write} break; }} "
                 f"default: {{ break; }} }} }}")
    tri = (f"{E}::" + {1: f"one({T.v0})", 2: f"two({T.v0}, {T.v0})",
                       3: f"tri({T.v0}, {T.v0}, {T.v0})"}[k])
    other = f"{E}::" + ("tri({0}, {0}, {0})" if k != 3
                        else "two({0}, {0})").format(T.v0)
    if pl == "br_local":
        init, x = [f"mut {E} p = {tri};"], "p"
    elif pl == "br_rec":
        decls.append(f"export class {C} {{ public: mut int k; mut {E} f; "
                     f"constexpr {C}({E} f) : k(2), f(std::move(f)) {{}} }};")
        init, x = [f"mut {C} s = {C}({tri});"], "s.f"
    elif pl == "br_array":
        init, x = [f"mut {E}[2] a = {{{E}::none, {tri}}};"], "a[1]"
    else:
        decls.append(f"export class {C} {{ public: mut int k; mut {E} f; "
                     f"constexpr {C}({E} f) : k(2), f(std::move(f)) {{}} }};")
        init, x = [f"mut std::unique_ptr<{C}> u = std::make_unique<{C}>("
                   f"{tri});"], "(*u).f"
    body = list(init)
    if kind == "once":
        body += [f"bw_{n}({x});", f"r = r + rd_{n}({x});"]
    else:
        body += [f"bw_{n}({x});", f"r = r + rd_{n}({x});",
                 f"{x} = {other};", f"bw_{n}({x});",
                 f"r = r + rd_{n}({x});",
                 f"{x} = {tri};", f"bw_{n}({x});", f"bw_{n}({x});",
                 f"r = r + rd_{n}({x});", f"{x} = {E}::none;",
                 f"r = r + rd_{n}({x});"]
    inner = "\n  ".join(body)
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  {inner}\n"
              "  return r;\n}")
    return decls, helper


# ------------------------------- pointers across an array's lifetime events
#
# A pointer to an element (formed directly, through a local reference, or
# returned from a call) used after the array's storage starts a new
# lifetime: moved out whole and assigned again, assigned whole, declared
# again in each loop iteration, or one element moved out and assigned
# again. "saved" forms the pointer before the event and compares it with a
# fresh one after; "fresh" forms it after. Keys:
#   <place>/<event>/<op>/<form>/ptrlife/<saved|fresh>/function

PL_PLACES = ["pl_int", "pl_rec", "pl_str"]
PL_EVENTS = ["none", "move_whole", "assign_whole", "loop_decl", "elem_move"]
PL_OPS = ["eq", "diff", "plus1", "read_write",
          # How a record element is named: p->k, a reference bound to *p,
          # and += through (*p).k, p->k and the reference.
          "rw_arrow", "rw_bind", "add_star", "add_arrow", "add_bind",
          "inc", "cmpd"]
# call_only: q and the base are returned from a call too, so no direct
# `&a[i]` in the case hides the call form.
PL_FORMS = ["direct", "ref_local", "call", "call_only"]
PL_WHEN = ["saved", "fresh"]


def pl_cases() -> list[Case]:
    return [Case(pl, ev, op, fm, "ptrlife", wh)
            for pl, ev, op, fm, wh in itertools.product(
                PL_PLACES, PL_EVENTS, PL_OPS, PL_FORMS, PL_WHEN)]


def render_pl(case: Case, n: int) -> tuple[list[str], str]:
    pl, ev, op, fm, wh = (case.shape, case.value, case.designator,
                          case.timing, case.later)
    if ev == "loop_decl" and wh == "saved":
        raise NotApplicable("a pointer saved in an earlier iteration dangles")
    if op in ("rw_arrow", "rw_bind", "add_star", "add_arrow", "add_bind") \
            and pl == "pl_int":
        raise NotApplicable("an int element has no member to name")
    decls: list[str] = []
    E = {"pl_int": "int", "pl_rec": f"Li_{n}", "pl_str": f"Ls_{n}"}[pl]
    if pl == "pl_rec":
        decls.append(f"export class {E} {{ public: mut int a; mut int k; "
                     f"constexpr {E}(int x) : a(x), k(x + 1) {{}} }};")
    elif pl == "pl_str":
        decls.append(f"export class {E} {{ public: mut std::string s; "
                     f"mut int k; constexpr {E}(int x) : "
                     f"s(std::string(\"ab\")), k(x) {{}} }};")
    if pl == "pl_int":
        mk = lambda v: str(v)  # noqa: E731
        rd = lambda p: f"*{p}"  # noqa: E731
        held = lambda x: x  # noqa: E731
    else:
        mk = lambda v: f"{E}({v})"  # noqa: E731
        rd = lambda p: f"(*{p}).k"  # noqa: E731
        held = lambda x: f"{x}.k"  # noqa: E731
    lit = lambda b: "{" + ", ".join(mk(b + j) for j in range(3)) + "}"  # noqa
    decls.append(f"constexpr int tot_{n}({E}[3] v) {{ return "
                 + (" + ".join(f"v[{j}]" for j in range(3)) if pl == "pl_int"
                    else " + ".join(f"v[{j}].k" for j in range(3)))
                 + "; }")
    decls.append(f"constexpr {E}* ad_{n}(mut {E}& x) {{ unsafe {{ "
                 f"return &x; }} }}")
    form = {"direct": lambda v: [f"{v} = &a[1];"],
            "ref_local": lambda v: [f"{{ mut {E}& z_ = a[1]; {v} = &z_; }}"],
            "call": lambda v: [f"{v} = ad_{n}(a[1]);"],
            "call_only": lambda v: [f"{v} = ad_{n}(a[1]);"]}[fm]
    event = {
        "none": [],
        "move_whole": ([f"r = r + tot_{n}(std::move(a));"] if pl == "pl_int"
                       else [f"mut {E}[3] b_ = std::move(a);",
                             "r = r + b_[1].k;"]) + [f"a = {lit(4)};"],
        "assign_whole": [f"a = {lit(7)};"],
        "loop_decl": [],
        "elem_move": [f"auto m_ = std::move(a[1]);",
                      f"r = r + {held('m_')};", f"a[1] = {mk(9)};"],
    }[ev]
    body = [f"mut {E}[3] a = {lit(1)};", f"mut {E}* p = nullptr;",
            f"mut {E}* s_ = nullptr;"]
    if wh == "saved":
        body += form("s_")
    body += event
    body += form("p")
    if fm == "call_only":
        body += [f"mut {E}* q = ad_{n}(a[1]);", f"mut {E}* b0 = ad_{n}(a[0]);"]
    else:
        body += [f"mut {E}* q = &a[1];", f"mut {E}* b0 = &a[0];"]
    if wh == "saved":
        body += ["if (s_ == p) { r = r + 100; } "
                 "if (s_ == q) { r = r + 200; }"]
    body += {
        "eq": ["if (p == q) { r = r + 1; } if (p != q) { r = r + 2; }"],
        "diff": ["r = r + int(p - b0) * 10 + int(q - p);"],
        "plus1": [f"r = r + {rd('(p + 1)')};",
                  "if (p + 1 == q + 1) { r = r + 1000; }"],
        "read_write": [f"r = r + {rd('p')};", f"{rd('p')} = 8;",
                       f"r = r + 10 * {held('a[1]')};"],
        "rw_arrow": ["r = r + p->k;", "p->k = 8;",
                     f"r = r + 10 * {held('a[1]')};"],
        "rw_bind": [f"mut {E}& e_ = *p;", "r = r + e_.k;", "e_.k = 8;",
                    f"r = r + 10 * {held('a[1]')};"],
        "add_star": ["(*p).k += 8;", f"r = r + 10 * {held('a[1]')};"],
        "add_arrow": ["p->k += 8;", f"r = r + 10 * {held('a[1]')};"],
        "add_bind": [f"mut {E}& e_ = *p;", "e_.k += 8;",
                     f"r = r + 10 * {held('a[1]')};"],
        "cmpd": compound_seq(rd('p')) + [f"r = r + 10 * {held('a[1]')};"],
        "inc": [f"{rd('p')}++;", f"r = r + (++{rd('p')}) * 3;",
                f"r = r + ({rd('p')}--) + 10 * {held('a[1]')};"],
    }[op]
    if wh == "saved":
        body.append(f"r = r + {rd('s_')};")
    inner = "\n    ".join(["unsafe {"] + ["  " + b for b in body] + ["}"])
    if ev == "loop_decl":
        text = f"for (mut int k_ = 0; k_ < 3; k_++) {{\n    {inner}\n  }}"
    else:
        text = "{\n    " + inner + "\n  }"
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  {text}\n"
              "  return r;\n}")
    return decls, helper


# ------------------------------------------------------ pointer escape
#
# A pointer to a place formed in the function that uses it (`here`
# directly, `here_ref` through a local reference), returned from the
# function that formed it, or passed back through two calls; then read,
# written, compared with a second pointer formed the same way (`same`) or
# directly (`direct`), and for elements stepped by one. Keys:
#   <place>/<escape>/<op>/<same|direct>/ptresc/one/function

PE_PLACES = ["e_local", "e_field", "e_elem", "e_recarr", "e_payload",
             "e_vector", "e_heap"]
PE_ESCAPES = ["here", "here_ref", "returned", "two_calls"]
PE_OPS = ["read", "write", "eq", "plus1", "inc"]
PE_SECOND = ["same", "direct"]
PE_ELEMENTS = {"e_elem", "e_recarr", "e_vector"}


def pe_cases() -> list[Case]:
    return [Case(pl, es, op, sc, "ptresc", "one")
            for pl, es, op, sc in itertools.product(
                PE_PLACES, PE_ESCAPES, PE_OPS, PE_SECOND)]


def render_pe(case: Case, n: int) -> tuple[list[str], str]:
    pl, esc, op, second = (case.shape, case.value, case.designator,
                           case.timing)
    if op == "plus1" and pl not in PE_ELEMENTS:
        raise NotApplicable("only an element has a next element")
    R, J, E = f"Er_{n}", f"Ej_{n}", f"Ep_{n}"
    decls = [f"constexpr int* f1_{n}(mut int& x) {{ unsafe {{ "
             f"return &x; }} }}",
             f"constexpr int* f2_{n}(mut int& x) {{ return f1_{n}(x); }}"]
    init = ["mut int y = 6;"]
    if pl == "e_local":
        init.append("mut int x = 5;")
        place, other, nxt = "x", "y", None
    elif pl in ("e_field", "e_heap"):
        decls.append(f"export class {R} {{ public: mut int a = 4; "
                     f"mut int b = 5; constexpr {R}() {{}} }};")
        if pl == "e_field":
            init.append(f"mut {R} s{{}};")
            place, other, nxt = "s.b", "s.a", None
        else:
            init.append(f"mut std::unique_ptr<{R}> h = "
                        f"std::make_unique<{R}>();")
            place, other, nxt = "h->b", "h->a", None
    elif pl == "e_elem":
        init.append("mut int[3] a = {1, 2, 3};")
        place, other, nxt = "a[1]", "a[0]", "a[2]"
    elif pl == "e_recarr":
        decls.append(f"export class {J} {{ public: mut int k = 7; "
                     f"mut int[3] v = {{1, 2, 3}}; mut int z = 6; "
                     f"constexpr {J}() {{}} }};")
        init.append(f"mut {J} s{{}};")
        place, other, nxt = "s.v[1]", "s.v[0]", "s.v[2]"
    elif pl == "e_vector":
        init += ["mut std::vector<int> v{};", "v.push_back(1);",
                 "v.push_back(2);", "v.push_back(3);"]
        place, other, nxt = "v[1]", "v[0]", "v[2]"
    else:
        decls.append(f"export enum {E} {{ none, two(int a, int b), "
                     f"num(int n) }};")
        decls.append(f"constexpr int pr_{n}({E}& v) {{ switch (v) {{ "
                     f"case {E}::two(auto& a, auto& b): return b; "
                     f"default: return 0; }} }}")
        decls.append(f"constexpr int* pf1_{n}(mut {E}& v) {{ switch (v) {{ "
                     f"case {E}::two(auto& a, mut auto& b): {{ unsafe {{ "
                     f"return &b; }} }} default: {{ unsafe {{ "
                     f"return nullptr; }} }} }} }}")
        decls.append(f"constexpr int* pf2_{n}(mut {E}& v) {{ switch (v) {{ "
                     f"case {E}::two(auto& a, mut auto& b): {{ "
                     f"return f1_{n}(b); }} default: {{ unsafe {{ "
                     f"return nullptr; }} }} }} }}")
        init.append(f"mut {E} v = {E}::two(1, 2);")
        place, other, nxt = None, "y", None

    def form(how: str, var: str, e: str | None) -> list[str]:
        """Statements that set VAR to a pointer to E, formed HOW."""
        if pl == "e_payload" and e is None:
            arm = {"here": f"{var} = &b_;",
                   "here_ref": f"{{ mut int& z_ = b_; {var} = &z_; }}"}
            if how in arm:
                return [f"switch (v) {{ case {E}::two(auto& a_, "
                        f"mut auto& b_): {{ {arm[how]} break; }} "
                        f"default: {{ break; }} }}"]
            return [f"{var} = {'pf1' if how == 'returned' else 'pf2'}"
                    f"_{n}(v);"]
        return {"here": [f"{var} = &{e};"],
                "here_ref": [f"{{ mut int& z_ = {e}; {var} = &z_; }}"],
                "returned": [f"{var} = f1_{n}({e});"],
                "two_calls": [f"{var} = f2_{n}({e});"]}[how]

    by_name = f"pr_{n}(v)" if pl == "e_payload" else place
    qhow = esc if second == "same" else "here"
    body = init + ["unsafe {", "mut int* p = nullptr;",
                   "mut int* q = nullptr;", "mut int* o = nullptr;"]
    body += form(esc, "p", place)
    if op == "read":
        body += [f"r = r + *p * 10 + {by_name};"]
    elif op == "write":
        body += ["*p = 8;", f"r = r + {by_name} * 10 + *p;"]
    elif op == "inc":
        body += ["(*p)++;", "r = r + (--(*p)) * 3;", "++(*p);",
                 f"r = r + {by_name} * 10 + ((*p)--);"]
    elif op == "eq":
        body += form(qhow, "q", place)
        body += form(qhow if pl != "e_payload" else "here", "o", other)
        body += ["if (p == q) { r = r + 1; } if (p != q) { r = r + 2; }",
                 "if (p == o) { r = r + 10; } if (p != o) { r = r + 20; }",
                 "r = r + *q * 100;"]
    else:
        body += form(qhow, "q", nxt)
        body += ["r = r + *(p + 1);",
                 "if (p + 1 == q) { r = r + 100; }",
                 "if (q - 1 == p) { r = r + 1000; }"]
    body.append("}")
    inner = "\n  ".join(body)
    helper = (f"constexpr int h_{n}() {{\n  mut int r = 0;\n  {inner}\n"
              "  return r;\n}")
    return decls, helper


# -------------------------------------- distinct places, shared address
#
# Pointers to different places that a compiled program may place at one
# address: one past an array field's end against the next field, one past
# a local array against another local, and fields of two variants of one
# payload. The interpreter says unequal; it is the reference. Keys:
#   <shape>/<p form>/<q form>/eq/ptralias/one/function

PA_SHAPES = ["end_field", "end_local", "variant_other", "variant_back"]
PA_FORMS = ["direct", "ref"]


def pa_cases() -> list[Case]:
    return [Case(sh, pf, qf, "eq", "ptralias", "one")
            for sh, pf, qf in itertools.product(PA_SHAPES, PA_FORMS,
                                                PA_FORMS)]


def render_pa(case: Case, n: int) -> tuple[list[str], str]:
    sh, pf, qf = case.shape, case.value, case.designator
    J, V = f"Aj_{n}", f"Av_{n}"
    decls = [f"constexpr int* f1_{n}(mut int& x) {{ unsafe {{ "
             f"return &x; }} }}"]

    def ptr(form: str, e: str) -> str:
        return f"&{e}" if form == "direct" else f"f1_{n}({e})"
    cmp = ["if (p == q) { r = r + 1; } if (p != q) { r = r + 2; }"]
    if sh == "end_field":
        decls.append(f"export class {J} {{ public: mut int[2] v = {{1, 2}}; "
                     f"mut int z = 6; mut int[2] w = {{3, 4}}; "
                     f"constexpr {J}() {{}} }};")
        body = [f"mut {J} j{{}};", "unsafe {",
                f"mut int* p = {ptr(pf, 'j.v[1]')} + 1;",
                f"mut int* q = {ptr(qf, 'j.z')};"] + cmp + [
                "r = r + 10 * *(p - 1);", "}"]
    elif sh == "end_local":
        body = ["mut int[2] a = {1, 2};", "mut int[2] b = {3, 4};",
                "unsafe {", f"mut int* p = {ptr(pf, 'a[1]')} + 1;",
                f"mut int* q = {ptr(qf, 'b[0]')};"] + cmp + [
                "r = r + 10 * *(p - 1) + 100 * *q;", "}"]
    else:
        decls.append(f"export enum class {V} {{ none, two(int a), "
                     f"num(int n) }};")

        def get(form: str, var: str) -> str:
            if form == "direct":
                arm = f"{var} = &a_;"
                arm2 = f"{var} = &n_;"
            else:
                arm = f"{var} = f1_{n}(a_);"
                arm2 = f"{var} = f1_{n}(n_);"
            return (f"switch (v) {{ case {V}::two(mut auto& a_): {{ {arm} "
                    f"break; }} case {V}::num(mut auto& n_): {{ {arm2} "
                    f"break; }} default: {{ break; }} }}")
        body = [f"mut {V} v = {V}::two(1);", "unsafe {",
                "mut int* p = nullptr;", "mut int* q = nullptr;",
                get(pf, "p"), f"v = {V}::num(5);"]
        if sh == "variant_back":
            body.append(f"v = {V}::two(3);")
        body += [get(qf, "q")] + cmp + ["r = r + 10 * *q;", "}"]
    inner = "\n  ".join(["mut int r = 0;"] + body)
    helper = f"constexpr int h_{n}() {{\n  {inner}\n  return r;\n}}"
    return decls, helper


# ------------------------------------------------- loops over containers
#
# A range-for over a container with each element binding, and a body that
# does nothing, reads, writes, passes the element by reference, breaks,
# continues, runs a nested loop, or returns from inside the loop; then the
# container is read again by index. Keys:
#   <container>/<binding>/<body>/<n0|n1|n3>/loopit/one/function

LI_CONTAINERS = ["li_arr", "li_vec", "li_str", "li_vec_rec", "li_vec_str",
                 "li_vec_own", "li_vec_vec", "li_rec_vec", "li_heap_vec"]
LI_BINDINGS = ["val", "ref", "mut"]
LI_BODIES = ["empty", "read", "write", "call_ref", "break", "continue",
             "nested", "return"]
LI_SIZES = ["n0", "n1", "n3"]


def li_cases() -> list[Case]:
    return [Case(c, b, body, n_, "loopit", "one")
            for c, b, body, n_ in itertools.product(
                LI_CONTAINERS, LI_BINDINGS, LI_BODIES, LI_SIZES)]


def render_li(case: Case, n: int) -> tuple[list[str], str]:
    cont, bind, body, size = (case.shape, case.value, case.designator,
                              case.timing)
    k = int(size[1:])
    if body in ("write",) and bind != "mut":
        raise NotApplicable("only a mut auto& element can be written")
    R, V = f"Lr_{n}", f"Lv_{n}"
    decls: list[str] = []
    vals = [4, 5, 6][:k]
    if cont == "li_arr":
        if k == 0:
            raise NotApplicable("an array has at least one element")
        T = "int"
        init = [f"mut int[{k}] c = {{{', '.join(map(str, vals))}}};"]
        C = "c"
    elif cont == "li_str":
        T = "char"
        init = [f"mut std::string c = std::string(\"{'abc'[:k]}\");"]
        C = "c"
    else:
        T, mk = {
            "li_vec": ("int", str),
            "li_rec_vec": ("int", str),
            "li_heap_vec": ("int", str),
            "li_vec_rec": (R, lambda x: f"{R}({x})"),
            "li_vec_str": ("std::string",
                           lambda x: f"std::string(\"{'abcdef'[:x - 3]}\")"),
            "li_vec_own": ("std::unique_ptr<int>",
                           lambda x: f"std::make_unique<int>({x})"),
            "li_vec_vec": ("std::vector<int>", None),
        }[cont]
        if cont == "li_vec_rec":
            decls.append(f"export class {R} {{ public: mut int a; "
                         f"mut std::string s; constexpr {R}(int x) : a(x), "
                         f"s(std::string(\"ab\")) {{}} }};")
        if cont in ("li_rec_vec", "li_heap_vec"):
            decls.append(f"export class {V} {{ public: mut int k = 1; "
                         f"mut std::vector<int> v{{}}; "
                         f"constexpr {V}() {{}} }};")
        if cont == "li_rec_vec":
            init, C = [f"mut {V} r{{}};"], "r.v"
        elif cont == "li_heap_vec":
            init, C = [f"mut std::unique_ptr<{V}> h = "
                       f"std::make_unique<{V}>();"], "h->v"
        else:
            init, C = [f"mut std::vector<{T}> c{{}};"], "c"
        for x in vals:
            if cont == "li_vec_vec":
                init.append(f"{{ mut std::vector<int> w{{}}; w.push_back({x});"
                            f" w.push_back({x + 1}); "
                            f"c.push_back(std::move(w)); }}")
            else:
                init.append(f"{C}.push_back({mk(x)});")
    if bind == "val" and cont == "li_vec_own":
        raise NotApplicable("an owner cannot be copied into the binding")
    score, write = {
        "int": (lambda e: e, lambda e: f"{e} = {e} + 10;"),
        "char": (lambda e: f"int(uint8_t({e}))",
                 lambda e: f"{e} = 'z';"),
        R: (lambda e: f"({e}.a + int({e}.s.size()))",
            lambda e: f"{e}.a = {e}.a + 1; {e}.s.push_back('c');"),
        "std::string": (lambda e: f"int({e}.size())",
                        lambda e: f"{e}.push_back('x');"),
        "std::unique_ptr<int>": (lambda e: f"(*{e})",
                                 lambda e: f"*{e} = *{e} + 10;"),
        "std::vector<int>": (lambda e: f"(int({e}.size()) * 10 + {e}[0])",
                             lambda e: f"{e}.push_back(9);"),
    }[T]
    if bind == "mut":
        decls.append(f"constexpr int cr_{n}(mut {T}& x) {{ "
                     f"{write('x')} return {score('x')}; }}")
    else:
        decls.append(f"constexpr int cr_{n}({T}& x) {{ "
                     f"return {score('x')}; }}")
    b = {"val": "auto e", "ref": "auto& e", "mut": "mut auto& e"}[bind]
    acc = "t = (t * 7 + {}) % 100003;"
    inner = {
        "empty": [],
        "read": [acc.format(score("e"))],
        "write": [write("e"), acc.format(score("e"))],
        "call_ref": [acc.format(f"cr_{n}(e)")],
        "break": ["i_ = i_ + 1;", "if (i_ == 2) { break; }",
                  acc.format(score("e"))],
        "continue": ["i_ = i_ + 1;", "if (i_ == 2) { continue; }",
                     acc.format(score("e"))],
        "nested": ["for (auto g : w_) { " + acc.format(f"g * {score('e')}")
                   + " }"],
        "return": ["i_ = i_ + 1;",
                   f"if (i_ == 2) {{ return t * 1000 + {score('e')}; }}",
                   acc.format(score("e"))],
    }[body]
    # Read the container again by index, after the loop.
    after = [f"t = t * 10 + int({C}.size());"] if cont != "li_arr" else []
    if k:
        after.append(acc.format(score(f"{C}[0]")))
        after.append(acc.format(score(f"{C}[{k - 1}]")))
    lines = init + ["mut int t = 1;", "mut int i_ = 0;",
                    "mut int[2] w_ = {2, 3};",
                    f"for ({b} : {C}) {{"] + ["  " + x for x in inner] + \
        ["}", "t = t * 10 + i_;"] + after
    text = "\n  ".join(lines)
    helper = f"constexpr int h_{n}() {{\n  {text}\n  return t;\n}}"
    return decls, helper


# ------------------------------------------------------------------ trees
#
# Recursive records built and walked at compile time, as markup builds its
# node trees: children held by value in a vector, behind owners, by index
# in an arena, or with a string field. Each case builds one tree shape, runs
# one operation over it with one traversal style, and folds the result.

TR_REPS = ["tr_vec", "tr_named", "tr_own", "tr_arena"]
TR_SHAPES = {
    "leaf": (1, []),
    "chain3": (1, [(2, [(3, [(4, [])])])]),
    "wide3": (1, [(2, []), (3, []), (4, [])]),
    "full2x2": (1, [(2, [(4, []), (5, [])]), (3, [(6, []), (7, [])])]),
    "skew": (1, [(2, [(4, [(6, [])])]), (3, [])]),
}
TR_OPS = ["count", "sum", "depth", "find", "mutate", "insert", "prune",
          "clone", "reassign"]
TR_TRAVERSALS = ["idx", "rfor", "acc"]


def tr_cases() -> list[Case]:
    return [Case(r, s, o, t, "tree", "one")
            for r, s, o, t in itertools.product(
                TR_REPS, list(TR_SHAPES), TR_OPS, TR_TRAVERSALS)]


def render_tr(case: Case, n: int) -> tuple[list[str], str]:
    rep, shape, op, trav = (case.shape, case.value, case.designator,
                            case.timing)
    T = f"Tn_{n}"
    arena = rep == "tr_arena"
    if arena and trav == "rfor" and op in ("mutate", "clone"):
        # Writing the arena while a range-for borrows one of its child
        # lists is a borrow error (GTI-S2017), not a macro case.
        raise NotApplicable("arena written during a range-for over it")
    named = rep == "tr_named"
    own = rep == "tr_own"
    decls: list[str] = []
    if arena:
        decls.append(f"export class {T} {{ public: mut std::vector<int> vals{{}}; "
                     f"mut std::vector<std::vector<int>> kids{{}}; "
                     f"constexpr {T}() {{}} }};")
        decls.append(f"constexpr int an_{n}(mut {T}& a, int v) {{ "
                     f"a.vals.push_back(v); mut std::vector<int> e{{}}; "
                     f"a.kids.push_back(std::move(e)); "
                     f"return int(a.vals.size()) - 1; }}")
    else:
        kid_t = f"std::unique_ptr<{T}>" if own else T
        extra = " mut std::string name;" if named else ""
        init = ', name(std::string("n"))' if named else ""
        decls.append(f"export class {T} {{ public: mut int v;{extra} "
                     f"mut std::vector<{kid_t}> kids{{}}; "
                     f"constexpr {T}(int x) : v(x){init} {{}} }};")
    # How a node's value, its i-th child and its child count are spelt.
    if arena:
        P = f"{T}& a, int i"
        MP = f"mut {T}& a, int i"
        val = "a.vals[uint64_t(i)]"
        nkids = "int(a.kids[uint64_t(i)].size())"
        kid = "a, a.kids[uint64_t(i)][uint64_t(j)]"
        root_args = "a, 0"
        name_score = ""
    else:
        P = f"{T}& n"
        MP = f"mut {T}& n"
        val = "n.v"
        nkids = "int(n.kids.size())"
        kid = "*n.kids[uint64_t(j)]" if own else "n.kids[uint64_t(j)]"
        root_args = "*r" if own else "r"
        name_score = " + int(n.name.size())" if named else ""

    def walk(name: str, ret: str, params: str, pre: list[str],
             each: str, post: str, mut: bool = False) -> str:
        """A recursive function visiting every child with the traversal
        style; `each` uses {c} for the recursive call's argument list."""
        if trav == "rfor" and not arena:
            b = "mut auto& k" if mut else "auto& k"
            c = "*k" if own else "k"
            loop = [f"for ({b} : n.kids) {{", "  " + each.replace("{c}", c), "}"]
        elif trav == "rfor":
            loop = ["for (auto c_ : a.kids[uint64_t(i)]) {",
                    "  " + each.replace("{c}", "a, c_"), "}"]
        else:
            loop = [f"for (mut int j = 0; j < {nkids}; j++) {{",
                    "  " + each.replace("{c}", kid), "}"]
        body = "\n  ".join(pre + loop + ([post] if post else []))
        return (f"constexpr {ret} {name}_{n}({params}) {{\n  {body}\n}}")

    acc = trav == "acc"
    # count / sum / depth / find, each with an accumulator form.
    if acc:
        decls.append(walk("cnt", "void", f"{P}, mut int& o",
                          ["o = o + 1;"], "cnt_%d({c}, o);" % n, ""))
        decls.append(walk("sm", "void", f"{P}, mut int& o",
                          [f"o = o + {val}{name_score};"],
                          "sm_%d({c}, o);" % n, ""))
        decls.append(walk("dp", "void", f"{P}, int d, mut int& o",
                          ["if (d > o) { o = d; }"],
                          "dp_%d({c}, d + 1, o);" % n, ""))
        decls.append(walk("fd", "void", f"{P}, int d, mut int& o",
                          [f"if (o < 0 && {val} == 5) {{ o = d * 10 + {val}; "
                           "return; }"],
                          "if (o < 0) { fd_%d({c}, d + 1, o); }" % n, ""))
        count = f"cnt_{n}({root_args}, o_);"
        calls = {
            "count": [f"mut int o_ = 0;", count, "return o_;"],
            "sum": ["mut int o_ = 0;", f"sm_{n}({root_args}, o_);",
                    "return o_;"],
            "depth": ["mut int o_ = 0;", f"dp_{n}({root_args}, 1, o_);",
                      "return o_;"],
            "find": ["mut int o_ = -1;", f"fd_{n}({root_args}, 0, o_);",
                     "return o_;"],
        }
    else:
        decls.append(walk("cnt", "int", P, ["mut int t = 1;"],
                          "t = t + cnt_%d({c});" % n, "return t;"))
        decls.append(walk("sm", "int", P, [f"mut int t = {val}{name_score};"],
                          "t = t + sm_%d({c});" % n, "return t;"))
        decls.append(walk("dp", "int", P, ["mut int t = 0;"],
                          "{ int k_ = dp_%d({c}); if (k_ > t) { t = k_; } }"
                          % n, "return t + 1;"))
        decls.append(walk("fd", "int", f"{P}, int d",
                          [f"if ({val} == 5) {{ return d * 10 + {val}; }}"],
                          "{ int k_ = fd_%d({c}, d + 1); "
                          "if (k_ >= 0) { return k_; } }" % n, "return -1;"))
        calls = {
            "count": [f"return cnt_{n}({root_args});"],
            "sum": [f"return sm_{n}({root_args});"],
            "depth": [f"return dp_{n}({root_args});"],
            "find": [f"return fd_{n}({root_args}, 0);"],
        }
    # Every op folds the tree's sum and count after it.
    sum_now = ("mut int o_ = 0; " f"sm_{n}({root_args}, o_); "
               "mut int c_ = 0; " f"cnt_{n}({root_args}, c_); "
               "return o_ * 100 + c_;") if acc else \
        (f"return sm_{n}({root_args}) * 100 + cnt_{n}({root_args});")
    MP_inc = MP.replace("mut int i", "int i") if arena else MP
    inc_each = "inc_%d({c});" % n
    if arena:
        decls.append(walk("inc", "void", MP_inc,
                          ["a.vals[uint64_t(i)] = a.vals[uint64_t(i)] + 1;"],
                          inc_each, "", mut=True))
    else:
        decls.append(walk("inc", "void", MP,
                          ["n.v = n.v + 1;"]
                          + (['n.name.push_back(\'x\');'] if named else []),
                          inc_each, "", mut=True))

    # Build the tree.
    lines: list[str] = []
    counter = [0]

    def build(spec, parent: str | None, root: bool) -> str:
        v, kids = spec
        k = counter[0]
        counter[0] += 1
        if arena:
            lines.append(f"int x{k} = an_{n}(a, {v});")
            if parent is not None:
                lines.append(f"a.kids[uint64_t({parent})].push_back(x{k});")
            for c in kids:
                build(c, f"x{k}", False)
            return f"x{k}"
        if own:
            lines.append(f"mut std::unique_ptr<{T}> x{k} = "
                         f"std::make_unique<{T}>({v});")
            for c in kids:
                cn = build(c, f"x{k}", False)
                lines.append(f"x{k}->kids.push_back(std::move({cn}));")
        else:
            lines.append(f"mut {T} x{k} = {T}({v});")
            for c in kids:
                cn = build(c, f"x{k}", False)
                lines.append(f"x{k}.kids.push_back(std::move({cn}));")
        return f"x{k}"

    if arena:
        lines.append(f"mut {T} a{{}};")
        build(TR_SHAPES[shape], None, True)
    else:
        rt = build(TR_SHAPES[shape], None, True)
        lines.append(f"mut auto r = std::move({rt});")
    R = ("r->" if own else "r.")
    if op in calls:
        lines += calls[op]
    elif op == "mutate":
        lines += [f"inc_{n}({root_args});", sum_now]
    elif op == "insert":
        if arena:
            lines += [f"int y_ = an_{n}(a, 9);",
                      "a.kids[0].push_back(y_);", sum_now]
        else:
            mk = (f"std::make_unique<{T}>(9)" if own else f"{T}(9)")
            first = ("r->kids[0]->kids" if own else "r.kids[0].kids")
            lines += [f"if ({R}kids.empty()) {{ {R}kids.push_back({mk}); }}",
                      f"else {{ {first}.push_back({mk}); }}", sum_now]
    elif op == "prune":
        tgt = "a.kids[0]" if arena else f"{R}kids"
        lines += [f"if (!{tgt}.empty()) {{ {tgt}.pop_back(); }}", sum_now]
    elif op == "clone":
        if arena:
            decls.append(f"constexpr {T} cl_{n}({T}& a) {{ mut {T} b{{}}; "
                         f"for (mut uint64_t i = 0u64; i < a.vals.size(); "
                         f"i++) {{ int x = an_{n}(b, a.vals[i]); "
                         f"for (mut uint64_t j = 0u64; j < a.kids[i].size(); "
                         f"j++) {{ b.kids[uint64_t(x)].push_back("
                         f"a.kids[i][j]); }} }} return b; }}")
            lines += [f"mut {T} b_ = cl_{n}(a);", f"inc_{n}(b_, 0);",
                      "mut int p_ = 0;" if acc else "",
                      (f"sm_{n}(b_, 0, p_);" if acc else
                       f"int p_ = sm_{n}(b_, 0);"),
                      "mut int q_ = 0;" if acc else "",
                      (f"sm_{n}(a, 0, q_);" if acc else
                       f"int q_ = sm_{n}(a, 0);"),
                      "return p_ * 1000 + q_;"]
        else:
            ch = (f"*n.kids[i]" if own else "n.kids[i]")
            mk = (f"std::make_unique<{T}>(cl_{n}({ch}))" if own else
                  f"cl_{n}({ch})")
            nm = "c.name = n.name.clone(); " if named else ""
            decls.append(f"constexpr {T} cl_{n}({T}& n) {{ mut {T} c = "
                         f"{T}(n.v); {nm}for (mut uint64_t i = 0u64; "
                         f"i < n.kids.size(); i++) {{ c.kids.push_back({mk});"
                         f" }} return c; }}")
            lines += [f"mut {T} b_ = cl_{n}({root_args});", f"inc_{n}(b_);"]
            if acc:
                lines += ["mut int p_ = 0;", f"sm_{n}(b_, p_);",
                          "mut int q_ = 0;", f"sm_{n}({root_args}, q_);"]
            else:
                lines += [f"int p_ = sm_{n}(b_);",
                          f"int q_ = sm_{n}({root_args});"]
            lines.append("return p_ * 1000 + q_;")
    elif op == "reassign":
        if arena:
            lines += [f"a = {T}();", f"int z0 = an_{n}(a, 8);",
                      f"int z1 = an_{n}(a, 5);", "a.kids[0].push_back(z1);",
                      sum_now]
        elif own:
            lines += [f"r = std::make_unique<{T}>(8);",
                      f"r->kids.push_back(std::make_unique<{T}>(5));",
                      sum_now]
        else:
            lines += [f"r = {T}(8);", f"r.kids.push_back({T}(5));", sum_now]
    lines = [l for l in lines if l]
    text = "\n  ".join(lines)
    helper = f"constexpr int h_{n}() {{\n  {text}\n}}"
    return decls, helper


# ------------------------------------------------- string views and sources
#
# A string_view taken from a literal, a parameter, a local string, a record
# field or a vector element, before or after its source is appended to
# (within capacity and past it), reassigned, moved or goes out of scope,
# then compared, searched, sliced, scanned, copied into a new string or
# passed to a function that returns a view. Text is empty or not. Keys:
#   <source>/<event>/<op>/<before|after>/strops/<text|empty>/function

SO_SOURCES = ["so_lit", "so_param", "so_local", "so_field", "so_elem"]
SO_EVENTS = ["none", "append_small", "append_big", "reassign", "move",
             "scope_out"]
SO_OPS = ["eq_chain", "starts_ends", "substr_find", "index_scan",
          "append_new", "view_fn"]
SO_TIMING = ["before", "after"]
SO_TEXT = ["text", "empty"]


def so_cases() -> list[Case]:
    return [Case(src, ev, op, tm, "strops", tx)
            for src, ev, op, tm, tx in itertools.product(
                SO_SOURCES, SO_EVENTS, SO_OPS, SO_TIMING, SO_TEXT)]


def render_so(case: Case, n: int) -> tuple[list[str], str]:
    src, ev, op, tm, tx = (case.shape, case.value, case.designator,
                           case.timing, case.later)
    owned = src in ("so_local", "so_field", "so_elem")
    if not owned and (ev != "none" or tm != "before"):
        raise NotApplicable("a literal or parameter has no owner to change")
    if ev == "none" and tm == "after":
        raise NotApplicable("no event to order the view against")
    if ev == "scope_out" and tm == "after":
        raise NotApplicable("the owner is gone after its scope")
    if owned and ev != "none" and tm == "before":
        # GTI-S2017: a live view freezes its owner, so changing, moving or
        # dropping the owner while the view is still used is rejected
        # statically. The rejected form tests no macro engine.
        raise NotApplicable("GTI rejects changing a string while a view of "
                            "it is still used (S2017)")
    if ev == "move" and src == "so_elem":
        raise NotApplicable("std::move cannot move a vector element (S2018)")
    if ev == "move" and tm == "after":
        raise NotApplicable("a view of a moved-from string is a use after "
                            "move (S2018)")
    T = "text-[x]-y" if tx == "text" else ""
    F = f"Sf_{n}"
    decls = [f"constexpr std::string_view pick_{n}(std::string_view s) {{ "
             f"return s.starts_with(\"text\") ? \"T\" : (s.empty() ? \"E\" "
             f": \"Other\"); }}"]
    if src == "so_field":
        decls.append(f"export class {F} {{ public: mut std::string s; "
                     f"mut int k; constexpr {F}(std::string x) : "
                     f"s(std::move(x)), k(3) {{}} }};")
    use = {
        "eq_chain": [f"if (v == \"{T}\") {{ r = r + 1; }} "
                     "else if (v == \"\") { r = r + 2; } "
                     "else if (v != \"other-[z]\") { r = r + 3; } "
                     "else { r = r + 4; }",
                     "if (v == \"text-\" || v == \"x\" || v == \"text-[x]-yq\")"
                     " { r = r + 10; }"],
        "starts_ends": ["if (v.starts_with(\"text-\")) { r = r + 1; }",
                        "if (v.ends_with(\"]-y\")) { r = r + 10; }",
                        "if (v.starts_with(\"\")) { r = r + 100; }",
                        "if (v.ends_with(\"q\")) { r = r + 1000; }"],
        "substr_find": ["if (v.contains(\"-\")) { uint64_t c = v.find(\"-\"); "
                        "r = r + int(c) * 10 + int(v.substr(c + 1u64).size()); }",
                        "if (v.substr(v.size()).empty()) { r = r + 1000; }",
                        "if (v.size() > 2u64) { r = r + 100 * "
                        "int(v.substr(1u64, 2u64).size()); }"],
        "index_scan": ["mut uint64_t i_ = 0u64;",
                       "while (i_ < v.size() && v[i_] != '[') { i_++; }",
                       "r = r + int(i_);",
                       "for (mut uint64_t j_ = 0u64; j_ < v.size(); j_++) { "
                       "if (uint8_t(v[j_]) >= uint8_t('a')) { r = r + 100; } }"],
        "append_new": ["mut std::string w_{\"<\"};", "w_.append(v);",
                       "w_.append(\">\");",
                       "r = r + int(w_.size());",
                       "if (w_.view().ends_with(\">\")) { r = r + 1000; }"],
        "view_fn": ["std::string_view p_ = pick_{n}(v);".format(n=n),
                    "r = r + int(p_.size()) * 10 + int(uint8_t(p_[0]));"],
    }[op]
    if src == "so_lit":
        body = [f"std::string_view v = \"{T}\";"] + use
        return decls, _so_helper(n, body)
    if src == "so_param":
        decls.append(f"constexpr int use_{n}(std::string_view v) {{ "
                     f"mut int r = 0; " + " ".join(use) + " return r; }")
        body = [f"mut std::string s{{\"{T}\"}};", "r = use_{n}(s.view());"
                .format(n=n), "s.append(\"q\");",
                f"r = r * 10 + use_{n}(s.view());"]
        return decls, _so_helper(n, body)
    owner = {"so_local": "s", "so_field": "o.s", "so_elem": "e[0]"}[src]
    make = {
        "so_local": [f"mut std::string s{{\"{T}\"}};"],
        "so_field": [f"mut {F} o = {F}(std::string(\"{T}\"));"],
        "so_elem": ["mut std::vector<std::string> e{};",
                    f"e.push_back(std::string(\"{T}\"));",
                    "e.push_back(std::string(\"zz\"));"],
    }[src]
    event = {
        "none": [],
        "append_small": [f"{owner}.append(\"q\");"],
        "append_big": ["for (mut int a_ = 0; a_ < 64; a_++) { "
                       f"{owner}.push_back('q'); }}"],
        "reassign": [f"{owner} = std::string(\"other-[z]\");"],
        "move": [f"std::string m_ = std::move({owner});",
                 "r = r + int(m_.size()) * 100000;"],
        "scope_out": [],
    }[ev]
    if ev == "scope_out":
        body = ["mut std::string_view v = \"\";", "{"] + \
            ["  " + x for x in make] + [f"  v = {owner}.view();", "}"] + use
    elif tm == "before":
        body = make + [f"std::string_view v = {owner}.view();"] + event + use
    else:
        body = make + event + [f"std::string_view v = {owner}.view();"] + use
    return decls, _so_helper(n, body)


def _so_helper(n: int, body: list[str]) -> str:
    inner = "\n  ".join(["mut int r = 0;"] + body)
    return f"constexpr int h_{n}() {{\n  {inner}\n  return r;\n}}"


# ---------------------------------------------------- integers at the edges
#
# Each integer width and signedness at a small value, its largest, one
# below its largest, and its smallest; then add, subtract, multiply, shift
# by one and by the width, bitwise ops, narrowing to eight bits, and digit
# extraction; computed on a local, or through a std::array field of a
# record written by a mut method and an out-parameter. Overflow, shift and
# conversion failures compare as whole tuples. Keys:
#   <type>/<op>/<edge>/<local|held>/ints/one/function

IN_TYPES = ["u8", "i8", "u32", "i32", "u64", "i64"]
IN_OPS = ["add", "sub", "mul", "shl", "shr", "shl_width", "bits", "narrow",
          "digits",
          # ++/-- with the result used, and as a statement.
          "pre_inc", "post_inc", "pre_dec", "post_dec", "inc_stmt",
          "dec_stmt"]
IN_INC = {"pre_inc": "++x", "post_inc": "x++", "pre_dec": "--x",
          "post_dec": "x--", "inc_stmt": "x++, x", "dec_stmt": "--x, x"}
IN_EDGES = ["small", "max", "near_max", "min"]
IN_ROUTES = ["local", "held"]
_IN = {
    # name, bits, signed, max, min
    "u8": ("uint8_t", 8, False, "uint8_t(255)", "uint8_t(0)"),
    "i8": ("int8_t", 8, True, "int8_t(127)", "int8_t(-128)"),
    "u16": ("uint16_t", 16, False, "uint16_t(65535)", "uint16_t(0)"),
    "i16": ("int16_t", 16, True, "int16_t(32767)", "int16_t(-32768)"),
    "u32": ("uint32_t", 32, False, "4294967295u32", "0u32"),
    "i32": ("int32_t", 32, True, "2147483647", "(-2147483647 - 1)"),
    "u64": ("uint64_t", 64, False, "18446744073709551615u64", "0u64"),
    "i64": ("int64_t", 64, True, "9223372036854775807i64",
            "(-9223372036854775807i64 - 1i64)"),
}


def in_cases() -> list[Case]:
    return [Case(t, op, e, rt, "ints", "one")
            for t, op, e, rt in itertools.product(
                IN_TYPES, IN_OPS, IN_EDGES, IN_ROUTES)]


def render_in(case: Case, n: int) -> tuple[list[str], str]:
    ty, op, edge, route = (case.shape, case.value, case.designator,
                           case.timing)
    T, bits, signed, mx, mn = _IN[ty]
    one, two = f"{T}(1)", f"{T}(2)"
    v = {"small": f"{T}(5)", "max": mx, "near_max": f"({mx} - {one})",
         "min": mn}[edge]
    # Eight-bit arithmetic is done in int32; convert back (a failure there
    # is the narrowing check, compared like any other).
    w = (lambda e: f"{T}({e})") if bits == 8 else (lambda e: e)
    v = w(v) if edge == "near_max" else v
    expr = {
        "add": f"x + {one}",
        "sub": f"x - {one}",
        "mul": f"x * {two}",
        "shl": f"x << {one}",
        "shr": f"x >> {one}",
        "shl_width": f"x << {T}({bits})",
        "bits": f"(x | {one}) ^ (x & {two})",
        "narrow": f"{T}({'int8_t' if signed else 'uint8_t'}(x))",
        "digits": f"dg_{n}(x)",
    }.get(op)
    inc = op in IN_INC
    if inc:
        expr = {"inc_stmt": "x", "dec_stmt": "x"}.get(op, IN_INC[op])
    pre = {"inc_stmt": "x++;", "dec_stmt": "--x;"}.get(op, "")
    if op not in ("narrow", "digits") and not inc:
        expr = w(expr)
    mod = f"{T}(100)"
    decls = []
    if op == "digits":
        decls.append(f"constexpr {T} dg_{n}({T} v) {{ mut {T} c = {T}(0); "
                     f"mut {T} k = v; mut {T} first = {T}(0); "
                     f"while (k != {T}(0)) {{ first = {w(f'k % {T}(10)')}; "
                     f"k = {w(f'k / {T}(10)')}; c = {w(f'c + {one}')}; }} "
                     f"return {w(f'c * {T}(10) + first')}; }}")
    score = f"int(y % {mod})"
    if route == "local":
        body = [f"mut {T} x = {v};"] + ([pre] if pre else []) + [
            f"{T} y = {expr};", f"return {score};"]
    else:
        W = f"Iw_{n}"
        decls.append(f"export class {W} {{ public: mut std::array<{T}, 4> w; "
                     f"constexpr {W}() : w(std::array<{T}, 4>()) {{}} "
                     f"constexpr void put(uint64_t i, {T} v) mut {{ "
                     f"w[i] = v; }} }};")
        decls.append(f"constexpr void ap_{n}(mut {T}& out, "
                     f"{'mut ' if inc else ''}{T} x) {{ {pre} "
                     f"out = {expr}; }}")
        decls.append(f"constexpr void ap2_{n}(mut {T}& out, {T} x) {{ "
                     f"ap_{n}(out, x); }}")
        body = [f"mut {W} s = {W}();", f"s.put(2u64, {v});",
                f"mut {T} o = {T}(0);", f"ap2_{n}(o, s.w[2]);",
                "s.put(1u64, o);", f"{T} y = s.w[1];",
                f"return {score} + int(s.w[3]);"]
    inner = "\n  ".join(body)
    return decls, f"constexpr int h_{n}() {{\n  {inner}\n}}"


# ------------------------------------------- a reference bound to *p
#
# A raw pointer to a value of each type, held in a local, on the heap, in
# a record field or in an array element; *p is then passed to a read-only
# reference parameter, a mut reference parameter (which writes), by
# value, copied first, or read in place. Before the use the place may be
# passed to a function, or (heap only) its owner moved. Every case also
# reads the place afterwards, so a write through the pointer shows.
# `payload`: the place is the payload of an enum, and p is the address of
# its binding `case has(mut auto& v)`; before the use the enum may be
# reassigned to an empty case, to the same case or to another case that
# also holds the type (re_none, re_same, re_other). Keys:
#   <type>/<target>/<pass>/<before>/derefref/one/function

DR_TYPES = ["i32", "u64", "bool", "char", "enum", "f32", "sv", "rec",
            "recd"]
DR_TARGETS = ["local", "heap", "field", "elem", "payload"]
DR_PASSES = ["constref", "mutref", "byvalue", "copy_first", "read",
             "arrow_read", "arrow_set", "star_set", "arrow_add",
             # How a record pointee is named, read / write / compound /
             # const method / mut method: (*p).m, p->m, or a reference
             # bound first (`mut T& r_ = *p;`).
             "star_read", "star_add", "bind_read", "bind_set", "bind_add",
             "arrow_get", "star_get", "bind_get", "arrow_bump",
             "star_bump", "bind_bump",
             # ++/-- on *p (numbers) and on p->b, (*p).b and r_.b (records).
             "inc_star", "inc_arrow", "inc_bind",
             # Every other compound assignment, ~ and <=.
             "cmpd_star", "cmpd_arrow", "cmpd_bind"]
DR_INC = {"inc_star", "inc_arrow", "inc_bind", "cmpd_star", "cmpd_arrow",
          "cmpd_bind"}
DR_FIELD_WRITES = ("arrow_read", "arrow_set", "star_set", "arrow_add",
                   "star_read", "star_add", "bind_read", "bind_set",
                   "bind_add", "arrow_get", "star_get", "bind_get",
                   "arrow_bump", "star_bump", "bind_bump")
DR_BEFORE = ["direct", "passed", "moved", "re_none", "re_same", "re_other"]


def dr_cases() -> list[Case]:
    return [Case(t, g, p, b, "derefref", "one")
            for t, g, p, b in itertools.product(
                DR_TYPES, DR_TARGETS, DR_PASSES, DR_BEFORE)]


def render_dr(case: Case, n: int) -> tuple[list[str], str]:
    ty, tgt, pas, bef = (case.shape, case.value, case.designator,
                         case.timing)
    if bef == "moved" and tgt != "heap":
        raise NotApplicable("only an owner can be moved")
    if bef.startswith("re_") != (tgt == "payload") and bef != "direct" \
            and bef != "passed":
        raise NotApplicable("only an enum is reassigned")
    if tgt == "heap" and ty == "sv":
        raise NotApplicable("make_unique<std::string_view> is rejected")
    if pas in DR_FIELD_WRITES and ty not in ("rec", "recd"):
        raise NotApplicable("only a record has a field")
    if pas in DR_INC and ty not in ("i32", "u64", "rec", "recd"):
        raise NotApplicable("++ needs an integer")
    if pas in ("inc_arrow", "inc_bind", "cmpd_arrow", "cmpd_bind") and \
            ty not in ("rec", "recd"):
        raise NotApplicable("-> and a bound field need a record")
    E, R, RD = f"Hc_{n}", f"Dr_{n}", f"Rd_{n}"
    T, init, alt, sc = {
        "i32": ("int", "7", "9", "x"),
        "u64": ("uint64_t", "9u64", "11u64", "int(x)"),
        "bool": ("bool", "true", "false", "x ? 1 : 2"),
        "char": ("char", "'q'", "'r'", "int(uint8_t(x))"),
        "enum": (E, f"{E}::b", f"{E}::a", f"x == {E}::b ? 5 : 6"),
        "f32": ("float", "float(1.5)", "float(2.5)", "int(x * float(2))"),
        "sv": ("std::string_view", '"abcd"', '"xy"', "int(x.size())"),
        "rec": (R, f"{R}(3, 4)", f"{R}(5, 6)", "x.a * 10 + x.b"),
        "recd": (RD, f"{RD}()", f"{RD}()", "x.a * 10 + x.b"),
    }[ty]
    decls = []
    if ty == "enum":
        decls.append(f"enum class {E} {{ a, b }};")
    if ty == "rec":
        decls.append(f"export class {R} {{ public: mut int a; mut int b; "
                     f"constexpr {R}(int x, int y) : a(x), b(y) {{}} "
                     f"constexpr int get() {{ return a * 10 + b; }} "
                     f"constexpr void bump() mut {{ b = b + 3; }} }};")
    if ty == "recd":
        # Default member values; a local of it is `mut Rd s{};`.
        decls.append(f"export class {RD} {{ public: mut int a = 4; "
                     f"mut int b = 5; constexpr {RD}() {{}} "
                     f"constexpr int get() {{ return a * 10 + b; }} "
                     f"constexpr void bump() mut {{ b = b + 3; }} }};")
    decls += [f"constexpr int sc_{n}({T}& x) {{ return {sc}; }}",
              f"constexpr int sm_{n}(mut {T}& x) {{ x = {alt}; "
              f"return {sc}; }}",
              f"constexpr int sv_{n}({T} x) {{ return {sc}; }}",
              f"constexpr int op_{n}(mut {T}& x) {{ return {sc}; }}"]
    if tgt == "local":
        setup = [f"mut {T} a{{}};" if ty == "recd" else f"mut {T} a = {init};"]
        place, ptr = "a", "&a"
    elif tgt == "heap":
        setup = [f"mut std::unique_ptr<{T}> s = "
                 f"std::make_unique<{T}>({init});"]
        place, ptr = "*s", "&*s"
    elif tgt == "field":
        F = f"Fh_{n}"
        decls.append(f"export class {F} {{ public: mut {T} f; mut int g; "
                     f"constexpr {F}({T} x) : f(std::move(x)), g(1) {{}} }};")
        setup, place, ptr = [f"mut {F} h = {F}({init});"], "h.f", "&h.f"
    elif tgt == "payload":
        Y = f"Py_{n}"
        decls.append(f"export enum class {Y} {{ none, has({T} v), "
                     f"other(int k, {T} w) }};")
        decls.append(f"constexpr int pyv_{n}({Y}& m) {{ switch (m) {{ "
                     f"case {Y}::has(auto& x): return {sc}; "
                     f"case {Y}::other(auto& k, auto& x): return 50 + ({sc}); "
                     f"default: return 99; }} }}")
        setup = [f"mut {Y} m = {Y}::has({init});"]
        place, ptr = None, None
    else:
        setup = [f"mut {T}[2] e = {{{init}, {alt}}};"]
        place, ptr = "e[0]", "&e[0]"
    in_place = re.sub(r"\bx\b", "(*p)", sc)
    if tgt == "payload":
        inner = [f"mut {T}* p = nullptr;",
                 f"switch (m) {{ case {Y}::has(mut auto& v): {{ p = &v; "
                 "break; } default: { break; } }"]
    else:
        inner = [f"mut {T}* p = {ptr};"]
    if bef == "passed":
        inner.append(f"r = r + pyv_{n}(m);" if tgt == "payload"
                     else f"r = r + op_{n}({place});")
    if bef == "re_none":
        inner.append(f"m = {Y}::none;")
    if bef == "re_same":
        inner.append(f"m = {Y}::has({alt});")
    if bef == "re_other":
        inner.append(f"m = {Y}::other(3, {alt});")
    if bef == "moved":
        inner.append("mut auto s2 = std::move(s);")
        place = "*s2"
    inner += {
        "constref": [f"r = r + sc_{n}(*p);"],
        "mutref": [f"r = r + sm_{n}(*p);"],
        "byvalue": [f"r = r + sv_{n}(*p);"],
        "copy_first": ["auto v_ = *p;", f"r = r + sc_{n}(v_);"],
        "read": [f"r = r + ({in_place});"],
        "arrow_read": ["r = r + p->a * 10 + p->b;"],
        "arrow_set": ["p->b = 9;", "r = r + p->b;"],
        "star_set": ["(*p).b = 9;", "r = r + p->b;"],
        "arrow_add": ["p->b += 9;", "r = r + p->b;"],
        "star_read": ["r = r + (*p).a * 10 + (*p).b;"],
        "star_add": ["(*p).b += 9;", "r = r + (*p).b;"],
        "bind_read": [f"mut {T}& r_ = *p;", "r = r + r_.a * 10 + r_.b;"],
        "bind_set": [f"mut {T}& r_ = *p;", "r_.b = 9;", "r = r + r_.b;"],
        "bind_add": [f"mut {T}& r_ = *p;", "r_.b += 9;", "r = r + r_.b;"],
        "arrow_get": ["r = r + p->get();"],
        "star_get": ["r = r + (*p).get();"],
        "bind_get": [f"mut {T}& r_ = *p;", "r = r + r_.get();"],
        "arrow_bump": ["p->bump();", "r = r + p->b;"],
        "star_bump": ["(*p).bump();", "r = r + (*p).b;"],
        "bind_bump": [f"mut {T}& r_ = *p;", "r_.bump();", "r = r + r_.b;"],
        "inc_star": (["(*p).b++;", "r = r + (++(*p).b) * 3;", "--(*p).b;",
                      "r = r + ((*p).b--);"] if ty in ("rec", "recd") else
                     ["(*p)++;", "++(*p);", "(*p)--;",
                      f"r = r + int((*p)++) + int(--(*p)) * 3;"]),
        "inc_arrow": ["p->b++;", "r = r + (++p->b) * 3;", "--p->b;",
                      "r = r + (p->b--);"],
        "inc_bind": [f"mut {T}& r_ = *p;", "r_.b++;", "r = r + (++r_.b) * 3;",
                     "--r_.b;", "r = r + (r_.b--);"],
        "cmpd_star": (compound_seq("(*p).b") if ty in ("rec", "recd") else
                      compound_seq("(*p)", cast=T)),
        "cmpd_arrow": compound_seq("p->b"),
        "cmpd_bind": [f"mut {T}& r_ = *p;"] + compound_seq("r_.b"),
    }[pas]
    if bef == "moved":
        # The new owner must live to the final read.
        inner.append(f"r = r * 100 + sc_{n}({place});")
        tail = []
    elif tgt == "payload":
        tail = [f"r = r * 100 + pyv_{n}(m);"]
    else:
        tail = [f"r = r * 100 + sc_{n}({place});"]
    body = (["mut int r = 0;"] + setup + ["unsafe {"]
            + ["  " + l for l in inner] + ["}"] + tail + ["return r;"])
    return decls, f"constexpr int h_{n}() {{\n  " + "\n  ".join(body) + "\n}"



# ------------------------------- pointers into vector items, container events
#
# A pointer to a vector item (the whole item, a field, a field of a nested
# record, or an element of an array field), item 1 of two, formed through
# a call (`arrvia`: the array element formed inside a function taking the
# item by reference; `boxarr`: an element of an array field of an object the
# vector owns through std::unique_ptr, so moving the vector's storage keeps
# the object in place; `arrret`: the address of a reference a function
# returns to the element; `arrcur`: the address of a range-for cursor over
# the item's array; `vcur`: the address of field b through a range-for
# cursor over the vector itself; `paybind`: the address of a payload binding
# of an enum field, `case num(mut auto& t)`; these four reach the place
# only through a reference the host may not be able to place); then the
# container ends, moves or keeps the item: reallocation,
# pop_back, pop then push, clear, shrinking or growing resize, insert
# before or after, swapping the vectors, moving the vector, assigning a new
# vector, reserve, the vector's scope ending, or the vector's owner being
# replaced. Then the pointer is read, written, or compared with a fresh
# pointer to the same place; `control` (target field only) does the same
# moves with no pointer at all, to tell an interpreter
# failure in the event itself from one about the pointer. Items are a record, a record with a string, or
# a record holding a vector. The interpreter decides which reads are dead.
# Keys:
#   <target>/<item>/<event>/<use>/vecitem/one/function

VI_TARGETS = ["item", "field", "nested", "arrfield", "arrvia", "boxarr",
              "arrret", "arrcur", "vcur", "paybind"]
VI_ITEMS = ["rec", "rec_str", "rec_vec"]
VI_EVENTS = ["realloc", "pop", "pop_push", "clear", "resize_down",
             "resize_up", "insert_before", "insert_after", "swap",
             "move_vec", "assign_vec", "reserve", "scope", "owner_reset",
             "reset_loop"]
VI_USES = ["read", "write", "cmp", "control", "inc"]


def vi_cases() -> list[Case]:
    return [Case(t, it, ev, u, "vecitem", "one")
            for t, it, ev, u in itertools.product(
                VI_TARGETS, VI_ITEMS, VI_EVENTS, VI_USES)]


def render_vi(case: Case, n: int) -> tuple[list[str], str]:
    tgt, item, ev, use = (case.shape, case.value, case.designator,
                          case.timing)
    if use == "control" and tgt not in ("field", "boxarr", "paybind"):
        raise NotApplicable("one pointer-free control per item, container"
                            " and event")
    It, Nn = f"It_{n}", f"Nn_{n}"
    extra = {"rec": "", "rec_str": 'mut std::string s = std::string("ab"); ',
             "rec_vec": "mut std::vector<int> w{}; "}[item]
    decls = [f"export class {Nn} {{ public: mut int b = 6; "
             f"constexpr {Nn}() {{}} }};",
             f"export class {It} {{ public: mut int a = 4; mut int b = 5; "
             f"mut {Nn} in{{}}; mut int[2] arr = {{1, 2}}; {extra}"
             f"constexpr {It}() {{}} }};",
             f"constexpr int* adr_{n}(mut int& z) {{ unsafe {{ return &z; }} }}",
             f"constexpr {It}* adri_{n}(mut {It}& z) {{ unsafe {{ "
             f"return &z; }} }}"]
    if tgt == "vcur" and ev == "scope":
        raise NotApplicable("the vector cursor needs the vector; scope "
                            "points at a lone item")
    if tgt == "paybind":
        extra += f"mut Pv_{n} pv = Pv_{n}::num(7); "
        decls[1] = (f"export class {It} {{ public: mut int a = 4; "
                    f"mut int b = 5; mut {Nn} in{{}}; mut int[2] arr = "
                    f"{{1, 2}}; {extra}constexpr {It}() {{}} }};")
        decls.insert(0, f"export enum Pv_{n} {{ none, num(int n) }};")
        decls.append(f"constexpr int* pbad_{n}(mut {It}& x) {{ switch "
                     f"(x.pv) {{ case Pv_{n}::none: return adr_{n}(x.b); "
                     f"case Pv_{n}::num(mut auto& t): return adr_{n}(t); "
                     "} }")
    if tgt == "arrret":
        decls.append(f"constexpr mut int& elr_{n}(mut {It}& x) {{ "
                     "return x.arr[1]; }")
    if tgt == "arrcur":
        decls.append(f"constexpr int* curad_{n}(mut {It}& x) {{ "
                     f"mut int* q = adr_{n}(x.arr[0]); mut int k = 0; "
                     f"for (mut auto& e : x.arr) {{ if (k == 1) {{ "
                     f"q = adr_{n}(e); }} k = k + 1; }} return q; }}")
    if tgt == "vcur":
        decls.append(f"constexpr int* vcurad_{n}(mut std::vector<{It}>& v)"
                     f" {{ mut int* q = adr_{n}(v[0u64].a); mut int k = 0; "
                     f"for (mut auto& e : v) {{ if (k == 1) {{ "
                     f"q = adr_{n}(e.b); }} k = k + 1; }} return q; }}")
    if tgt == "arrvia":
        decls.append(f"constexpr int* via_{n}(mut {It}& x) {{ "
                     f"return adr_{n}(x.arr[1]); }}")
    box = tgt == "boxarr"
    ET = f"std::unique_ptr<{It}>" if box else It
    mk = f"std::make_unique<{It}>()" if box else f"{It}()"
    dot = "->" if box else "."
    PT = f"{It}*" if tgt == "item" else "int*"
    path = {"item": lambda x: f"adri_{n}({x})",
            "field": lambda x: f"adr_{n}({x}.b)",
            "nested": lambda x: f"adr_{n}({x}.in.b)",
            "arrfield": lambda x: f"adr_{n}({x}.arr[1])",
            "arrvia": lambda x: f"via_{n}({x})",
            "boxarr": lambda x: f"adr_{n}({x}->arr[1])",
            "arrret": lambda x: f"adr_{n}(elr_{n}({x}))",
            "arrcur": lambda x: f"curad_{n}({x})",
            "vcur": lambda x: f"vcurad_{n}({x[:-len('[1u64]')]})",
            "paybind": lambda x: f"pbad_{n}({x})"}[tgt]
    place = "p->b" if tgt == "item" else "*p"
    V = "(*o)" if ev == "owner_reset" else "v"
    body = ["mut int r = 0;"]
    if ev == "owner_reset":
        body += [f"mut std::unique_ptr<std::vector<{ET}>> o = "
                 f"std::make_unique<std::vector<{ET}>>();"]
    if ev == "scope":
        body += [(f"mut {ET} keep = {mk};" if box else f"mut {It} keep{{}};"), f"mut {PT} p = {path('keep')};",
                 "{", f"  mut std::vector<{ET}> v{{}};",
                 f"  v.push_back({mk});", f"  v.push_back({mk});",
                 f"  p = {path('v[1u64]')};", "}"]
        cur = None
    else:
        if ev != "owner_reset":
            body += [f"mut std::vector<{ET}> v{{}};"]
        body += [f"{V}.push_back({mk});", f"{V}.push_back({mk});",
                 f"mut {PT} p = {path(V + '[1u64]')};"]
        cur = V
        body += {
            "realloc": ["mut int i_ = 0;", f"while (i_ < 20) {{ "
                        f"v.push_back({mk}); i_ = i_ + 1; }}"],
            "pop": ["v.pop_back();"],
            "pop_push": ["v.pop_back();", f"v.push_back({mk});"],
            "clear": ["v.clear();"],
            "resize_down": ["v.resize(1u64);"],
            "resize_up": ["v.resize(40u64);"],
            "insert_before": [f"v.insert(0u64, {mk});"],
            "insert_after": [f"v.insert(2u64, {mk});"],
            "swap": [f"mut std::vector<{ET}> w{{}};",
                     f"w.push_back({mk});",
                     "{ auto t_ = std::move(v); v = std::move(w); "
                     "w = std::move(t_); }"],
            "move_vec": [f"mut std::vector<{ET}> w = std::move(v);"],
            "assign_vec": [f"{{ mut std::vector<{ET}> z{{}}; "
                           f"z.push_back({mk}); z.push_back({mk}); "
                           "v = std::move(z); }"],
            "reserve": ["v.reserve(100u64);"],
            "owner_reset": [f"o = std::make_unique<std::vector<{ET}>>();"],
            # Item 1 replaced 20 times: a boxed item gets fresh storage
            # each time, so an old address is likely to come back.
            "reset_loop": ["mut int i_ = 0;", f"while (i_ < 20) {{ "
                           f"v[1u64] = {mk}; i_ = i_ + 1; }}"],
        }[ev]
        if ev in ("swap", "move_vec"):
            cur = "w"
    body += {
        "read": [f"unsafe {{ r = r + {place}; }}"],
        "write": [f"unsafe {{ {place} = 9; }}", "r = r + 1;"],
        "inc": [f"unsafe {{ {place}++; r = r + (++{place}) * 3; }}"],
        "control": [],
        "cmp": ([f"if ({cur}.size() > 1u64) {{ if ({path(cur + '[1u64]')}"
                 " == p) { r = r + 10; } }"] if cur else
                [f"if ({path('keep')} == p) {{ r = r + 10; }}"]),
    }[use]
    if cur:
        body += [f"if ({cur}.size() > 1u64) {{ r = r + {cur}[1u64]{dot}b * 100"
                 f" + {cur}[1u64]{dot}in.b * 1000 + {cur}[1u64]{dot}arr[1] * 10000;"
                 " }", f"r = r + int({cur}.size()) * 100000;"]
    else:
        body += [f"r = r + keep{dot}b * 100;"]
    if use == "control":
        body = [b for b in body if not b.lstrip().startswith(
            (f"mut {PT} p = ", "p = "))]
    body += ["return r;"]
    return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(body)
                   + "\n}")


# ------------------------------------- std container operations, no pointers
#
# Each public constexpr operation of vector, string, optional, unique_ptr,
# array and span, once or twice, over int, a plain class, a class holding a
# string and a class with a destructor (string: char only). No pointers: it
# finds operations native refuses or runs differently. The interpreter is
# the reference. Keys:
#   <type>/<elem>/<method>/call/stdops/one/function

SD_ELEMS = ["int", "plain", "str", "dtor", "char"]
SD_METHODS = {
    "vector": ["ctor_n", "size", "capacity", "empty", "front", "front_mut",
               "back", "back_mut", "at", "at_mut", "index", "index_mut",
               "begin", "begin_mut", "rbegin", "rbegin_mut", "range_for",
               "range_for_mut", "as_span", "as_mutable_span", "reserve",
               "resize", "resize_value", "push_back", "insert", "pop_back",
               "clear", "move", "assign"],
    "string": ["ctor_lit", "size", "empty",
               "find", "find_char", "rfind", "contains", "starts_with",
               "ends_with", "compare", "substr", "front", "back_mut",
               "capacity", "view", "at", "index_mut", "reserve", "resize",
               "shrink_to_fit", "push_back", "swap_elements", "pop_back",
               "append", "plus", "plus_assign", "replace", "insert", "erase",
               "clear", "clone", "swap", "eq", "move"],
    "optional": ["empty", "has_value", "bool", "value", "value_mut",
                 "value_rv", "deref", "value_or", "clone", "reset",
                 "emplace", "assign", "move"],
    "unique_ptr": ["make", "reset", "null_assign", "swap", "deref",
                   "deref_mut", "arrow", "bool", "eq_null", "move",
                   "make_arg", "make_val"],
    "array": ["ctor", "default", "size", "empty", "at", "at_mut", "index",
              "index_mut", "front", "back_mut", "begin", "begin_mut",
              "rbegin", "range_for", "as_span", "fill", "less", "greater"],
    "span": ["size", "empty", "front", "back", "at", "index", "first",
             "last", "subspan", "begin", "range_for", "rbegin"],
}


def sd_cases() -> list[Case]:
    return [Case(t, e, m, "call", "stdops", "one")
            for t, ms in SD_METHODS.items() for e in SD_ELEMS for m in ms]


def render_sd(case: Case, n: int) -> tuple[list[str], str]:
    ty, el, m = case.shape, case.value, case.designator
    if (ty == "string") != (el == "char"):
        raise NotApplicable("string is over char only; char only for string")
    cmp_ok = el in ("int", "char")
    if m in ("less", "greater", "value_or", "clone", "resize_value", "fill") \
            and ty != "string" and el not in ("int", "plain"):
        raise NotApplicable("needs an ordered or copyable element")
    P, S_, D = f"Sp_{n}", f"Ss_{n}", f"Sd_{n}"
    decls = []
    if el == "plain":
        decls.append(f"export class {P} {{ public: mut int a = 3; "
                     f"constexpr {P}() {{}} constexpr {P}(int k) : a(k) {{}} }};")
    if el == "str":
        decls.append(f"export class {S_} {{ public: mut int a = 3; "
                     f"mut std::string s = std::string(\"ab\"); "
                     f"constexpr {S_}() {{}} constexpr {S_}(int k) : a(k) {{}} }};")
    if el == "dtor":
        # Counts its cleanup into *cnt when cnt is set.
        decls.append(f"export class {D} {{ public: mut int a = 3; "
                     f"mut int* cnt = nullptr; "
                     f"constexpr {D}() {{}} constexpr {D}(int k) : a(k) {{}} "
                     f"~{D}() {{ if (cnt != nullptr) {{ unsafe {{ "
                     f"*cnt = *cnt + 1; }} }} }} }};")
    T = {"int": "int", "plain": P, "str": S_, "dtor": D, "char": "char"}[el]
    mk = {"int": lambda k: f"{k}", "plain": lambda k: f"{P}({k})",
          "str": lambda k: f"{S_}({k})", "dtor": lambda k: f"{D}({k})",
          "char": lambda k: f"'{chr(ord('a') + k % 26)}'"}[el]
    val = {"int": lambda e: f"({e})", "plain": lambda e: f"({e}).a",
           "str": lambda e: f"(({e}).a + int(({e}).s.size()))",
           "dtor": lambda e: f"({e}).a", "char": lambda e: f"int(uint8_t({e}))"}[el]
    b: list[str] = ["mut int r = 0;"]
    if ty == "vector":
        V = f"std::vector<{T}>"
        if m != "ctor_n":
            b += [f"mut {V} x{{}};", f"x.push_back({mk(5)});",
                  f"x.push_back({mk(6)});", f"x.push_back({mk(7)});"]
        b += {
            "ctor_n": [f"mut {V} x = {V}(3u64);", "r = r + int(x.size());"],
            "size": ["r = r + int(x.size());"],
            "capacity": ["r = r + (x.capacity() >= 3u64 ? 1 : 0);"],
            "empty": ["if (!x.empty()) { r = r + 1; }"],
            "front": [f"r = r + {val('x.front()')};"],
            "front_mut": [f"x.front() = {mk(9)};", f"r = r + {val('x[0u64]')};"],
            "back": [f"r = r + {val('x.back()')};"],
            "back_mut": [f"x.back() = {mk(9)};", f"r = r + {val('x[2u64]')};"],
            "at": [f"r = r + {val('x.at(1u64)')};"],
            "at_mut": [f"x.at(1u64) = {mk(9)};", f"r = r + {val('x[1u64]')};"],
            "index": [f"r = r + {val('x[1u64]')};"],
            "index_mut": [f"x[1u64] = {mk(9)};", f"r = r + {val('x[1u64]')};"],
            "begin": ["mut auto it = x.begin();", "++it;",
                      f"r = r + {val('*it')};"],
            "begin_mut": ["mut auto it = x.begin_mut();", "++it;",
                          f"*it = {mk(9)};", f"r = r + {val('x[1u64]')};"],
            "rbegin": ["auto it = x.rbegin();", f"r = r + {val('*it')};"],
            "rbegin_mut": ["mut auto it = x.rbegin_mut();", f"*it = {mk(9)};",
                           f"r = r + {val('x[2u64]')};"],
            "range_for": [f"for (auto& e : x) {{ r = r * 3 + {val('e')}; }}"],
            "range_for_mut": [f"for (mut auto& e : x) {{ e = {mk(4)}; }}",
                              f"r = r + {val('x[2u64]')};"],
            "as_span": ["auto s = x.as_span();",
                        f"r = r + int(s.size()) + {val('s[1u64]')};"],
            "as_mutable_span": ["mut auto s = x.as_mutable_span();",
                                f"s[1u64] = {mk(9)};",
                                f"r = r + {val('x[1u64]')};"],
            "reserve": ["x.reserve(50u64);", "r = r + (x.capacity() >= 50u64 ? 1 : 0);",
                        f"r = r + {val('x[2u64]')};"],
            "resize": ["x.resize(5u64);", "x.resize(2u64);",
                       f"r = r + int(x.size()) + {val('x[1u64]')};"],
            "resize_value": [f"x.resize(5u64, {mk(8)});",
                             f"r = r + {val('x[4u64]')};"],
            "push_back": [f"x.push_back({mk(8)});", f"r = r + {val('x[3u64]')};"],
            "insert": [f"x.insert(1u64, {mk(8)});",
                       f"r = r + {val('x[1u64]')} * 10 + {val('x[2u64]')};"],
            "pop_back": ["x.pop_back();", "r = r + int(x.size());"],
            "clear": ["x.clear();", "r = r + int(x.size()) + 1;"],
            "move": [f"mut {V} y = std::move(x);", f"r = r + {val('y[2u64]')};"],
            "assign": [f"mut {V} y{{}};", f"y.push_back({mk(1)});", "x = std::move(y);",
                       f"r = r + int(x.size()) + {val('x[0u64]')};"],
        }[m]
    elif ty == "string":
        if m != "ctor_lit":
            b += ['mut std::string x = std::string("hello");']
        b += {
            "ctor_lit": ['std::string x = std::string("abc");',
                         "r = r + int(x.size());"],
            "equals": ['if (x.equals("hello")) { r = r + 1; }'],
            "compare_bytes": ['r = r + x.compare_bytes("help") + 5;'],
            "size": ["r = r + int(x.size());"],
            "empty": ["if (!x.empty()) { r = r + 1; }"],
            "find": ['r = r + int(x.find("ll"));'],
            "find_char": ["r = r + int(x.find('o'));"],
            "rfind": ['r = r + int(x.rfind("l"));'],
            "contains": ['if (x.contains("ell")) { r = r + 1; }'],
            "starts_with": ['if (x.starts_with("he")) { r = r + 1; }'],
            "ends_with": ['if (x.ends_with("lo")) { r = r + 1; }'],
            "compare": ['r = r + x.compare("hellp") + 5;'],
            "substr": ["std::string y = x.substr(1u64, 3u64);",
                       "r = r + int(y.size()) + int(uint8_t(y[0u64]));"],
            "front": ["r = r + int(uint8_t(x.front()));"],
            "back_mut": ["x.back() = 'z';", "r = r + int(uint8_t(x[4u64]));"],
            "capacity": ["r = r + (x.capacity() >= 5u64 ? 1 : 0);"],
            "view": ["std::string_view v = x.view();", "r = r + int(v.size());"],
            "at": ["r = r + int(uint8_t(x.at(1u64)));"],
            "index_mut": ["x[1u64] = 'a';", "r = r + int(uint8_t(x[1u64]));"],
            "reserve": ["x.reserve(64u64);", "r = r + (x.capacity() >= 64u64 ? 1 : 0);"],
            "resize": ["x.resize(8u64);", "x.resize(2u64);", "r = r + int(x.size());"],
            "shrink_to_fit": ["x.shrink_to_fit();", "r = r + int(x.size());"],
            "push_back": ["x.push_back('!');", "r = r + int(x.size()) + int(uint8_t(x[5u64]));"],
            "swap_elements": ["x.swap_elements(0u64, 4u64);", "r = r + int(uint8_t(x[0u64]));"],
            "pop_back": ["x.pop_back();", "r = r + int(x.size());"],
            "append": ['x.append(" world");', "r = r + int(x.size());"],
            "plus": ['std::string y = x + " there";', "r = r + int(y.size());"],
            "plus_assign": ['x += "!!";', "r = r + int(x.size());"],
            "replace": ['x.replace(1u64, 2u64, "ipp");', "r = r + int(x.size()) + int(uint8_t(x[2u64]));"],
            "insert": ['x.insert(2u64, "XY");', "r = r + int(uint8_t(x[2u64])) + int(x.size());"],
            "erase": ["x.erase(1u64, 2u64);", "r = r + int(x.size()) + int(uint8_t(x[1u64]));"],
            "clear": ["x.clear();", "r = r + int(x.size()) + 1;"],
            "clone": ["std::string y = x.clone();", "r = r + int(y.size());"],
            "swap": ['mut std::string y = std::string("ab");', "x.swap(y);",
                     "r = r + int(x.size()) * 10 + int(y.size());"],
            "eq": ['if (x == "hello") { r = r + 1; }', 'if (x != "hellx") { r = r + 2; }'],
            "move": ["mut std::string y = std::move(x);", "r = r + int(y.size());"],
        }[m]
    elif ty == "optional":
        O = f"std::optional<{T}>"
        if m != "empty":
            b += [f"mut {O} x = {O}({mk(5)});"]
        b += {
            "empty": [f"mut {O} x{{}};", "if (!x.has_value()) { r = r + 1; }"],
            "has_value": ["if (x.has_value()) { r = r + 1; }"],
            "bool": ["if (x) { r = r + 1; }"],
            "value": [f"r = r + {val('x.value()')};"],
            "value_mut": [f"x.value() = {mk(9)};", f"r = r + {val('x.value()')};"],
            "value_rv": [f"{T} y = std::move(x).value();", f"r = r + {val('y')};"],
            "deref": [f"r = r + {val('*x')};"],
            "value_or": [f"r = r + {val(f'x.value_or({mk(1)})')};"],
            "clone": [f"{O} y = x.clone();", f"r = r + {val('y.value()')};"],
            "reset": ["x.reset();", "if (!x.has_value()) { r = r + 1; }"],
            "emplace": [f"x.emplace({mk(8)});", f"r = r + {val('x.value()')};"],
            "assign": [f"x = {O}({mk(8)});", f"r = r + {val('x.value()')};"],
            "move": [f"mut {O} y = std::move(x);", f"r = r + {val('y.value()')};"],
        }[m]
    elif ty == "unique_ptr":
        U = f"std::unique_ptr<{T}>"
        cls = el in ("plain", "str", "dtor")
        if m in ("make_arg", "make_val") and not cls:
            raise NotApplicable("make_arg and make_val construct classes")

        def made(name, k):
            # make_val: make_unique<T>(k), a constructor from a plain value
            # (no object argument); otherwise default-construct and set.
            out = ([f"mut {U} {name} = std::make_unique<{T}>({k});"]
                   if m == "make_val" else
                   [f"mut {U} {name} = std::make_unique<{T}>();",
                    f"{name}->a = {k};"])
            if el == "dtor":
                out.append(f"{name}->cnt = cad_{n}(cn);")
            return out
        if cls and m != "make_arg":
            # make_unique<T>() runs in both engines; set the fields after.
            decls.append(f"constexpr int* cad_{n}(mut int& z) {{ unsafe {{ "
                         "return &z; } }")
            b = ["mut int cn = 0;", "mut int r = 0;", "{"]
            b += made("x", 5)
            mk_u = None
        else:
            b += [f"mut {U} x = std::make_unique<{T}>({mk(5)});"]
        b += {
            "make": [f"r = r + {val('*x')};"],
            "reset": ["x.reset();", "if (x == nullptr) { r = r + 1; }"],
            "null_assign": ["x = nullptr;", "if (!x) { r = r + 1; }"],
            "make_arg": [f"r = r + {val('*x')};"],
            "make_val": made("y", 6) + [f"r = r + {val('*x')} * 10 + "
                                        f"{val('*y')};"],
            "swap": ((made("y", 6) if cls else
                      [f"mut {U} y = std::make_unique<{T}>({mk(6)});"])
                     + ["x.swap(y);"] +
                     [f"r = r + {val('*x')} * 10 + {val('*y')};"]),
            "deref": [f"r = r + {val('*x')};"],
            "deref_mut": ([f"(*x).a = 9;", f"r = r + {val('*x')};"] if cls
                          else [f"*x = {mk(9)};", f"r = r + {val('*x')};"]),
            "arrow": ([f"r = r + x->a;"] if el in ("plain", "str", "dtor")
                      else [f"r = r + {val('*x')};"]),
            "bool": ["if (x) { r = r + 1; }"],
            "eq_null": ["if (x != nullptr) { r = r + 1; }"],
            "move": [f"mut {U} y = std::move(x);", f"r = r + {val('*y')};"],
        }[m]
        if m == "arrow" and el not in ("plain", "str", "dtor"):
            raise NotApplicable("-> needs a class element")
        if cls and m != "make_arg":
            # Close the scope so every cleanup has run, then add the count.
            b += ["}", "return r * 100 + cn;"]
            return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(b)
                           + "\n}")
    elif ty == "array":
        A = f"std::array<{T}, 3>"
        if m != "default":
            b += [f"mut {A} x = {A}({{{mk(5)}, {mk(6)}, {mk(7)}}});"]
        b += {
            "ctor": [f"r = r + {val('x[0u64]')};"],
            "default": [f"mut {A} x{{}};", "r = r + int(x.size());"],
            "size": ["r = r + int(x.size());"],
            "empty": ["if (!x.empty()) { r = r + 1; }"],
            "at": [f"r = r + {val('x.at(1u64)')};"],
            "at_mut": [f"x.at(1u64) = {mk(9)};", f"r = r + {val('x[1u64]')};"],
            "index": [f"r = r + {val('x[2u64]')};"],
            "index_mut": [f"x[2u64] = {mk(9)};", f"r = r + {val('x[2u64]')};"],
            "front": [f"r = r + {val('x.front()')};"],
            "back_mut": [f"x.back() = {mk(9)};", f"r = r + {val('x[2u64]')};"],
            "begin": ["mut auto it = x.begin();", "++it;", f"r = r + {val('*it')};"],
            "begin_mut": ["mut auto it = x.begin_mut();", f"*it = {mk(9)};",
                          f"r = r + {val('x[0u64]')};"],
            "rbegin": ["auto it = x.rbegin();", f"r = r + {val('*it')};"],
            "range_for": [f"for (auto& e : x) {{ r = r * 3 + {val('e')}; }}"],
            "as_span": ["auto s = x.as_span();", f"r = r + {val('s[1u64]')};"],
            "fill": [f"x.fill({mk(4)});", f"r = r + {val('x[2u64]')};"],
            "less": [f"{A} y = {A}({{{mk(5)}, {mk(6)}, {mk(8)}}});",
                     "if (x < y) { r = r + 1; }"],
            "greater": [f"{A} y = {A}({{{mk(5)}, {mk(6)}, {mk(8)}}});",
                        "if (y > x) { r = r + 1; }"],
        }[m]
    else:
        b += [f"mut std::vector<{T}> x{{}};", f"x.push_back({mk(5)});",
              f"x.push_back({mk(6)});", f"x.push_back({mk(7)});",
              "auto s = x.as_span();"]
        b += {
            "size": ["r = r + int(s.size());"],
            "empty": ["if (!s.empty()) { r = r + 1; }"],
            "front": [f"r = r + {val('s.front()')};"],
            "back": [f"r = r + {val('s.back()')};"],
            "at": [f"r = r + {val('s.at(1u64)')};"],
            "index": [f"r = r + {val('s[2u64]')};"],
            "first": ["auto t = s.first(2u64);", f"r = r + int(t.size()) + {val('t[1u64]')};"],
            "last": ["auto t = s.last(2u64);", f"r = r + {val('t[0u64]')};"],
            "subspan": ["auto t = s.subspan(1u64, 2u64);", f"r = r + {val('t[1u64]')};"],
            "begin": ["mut auto it = s.begin();", "++it;", f"r = r + {val('*it')};"],
            "range_for": [f"for (auto& e : s) {{ r = r * 3 + {val('e')}; }}"],
            "rbegin": ["auto it = s.rbegin();", f"r = r + {val('*it')};"],
        }[m]
    b += ["return r;"]
    return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(b) + "\n}")


# ------------------------------------------------ increment and decrement
#
# Prefix and postfix ++ and --, as a statement and with the result used,
# for every family that writes a place. incdec(op, P) spells op on place P.

INC_OPS = ["pre_inc", "post_inc", "pre_dec", "post_dec", "pre_inc_use",
           "post_inc_use", "pre_dec_use", "post_dec_use"]


# For the large families, four that cover prefix/postfix, ++/-- and
# statement/used in pairs.
INC_PAIRS = ["pre_inc", "post_inc_use", "post_dec", "pre_dec_use"]


def compound_seq(place: str, acc: str = "r", cast: str = "") -> list[str]:
    """Every compound assignment but +=, then ~ and <=, on one place."""
    one = (lambda v: f"{cast}({v})") if cast else str
    return [f"{place} -= {one(1)};", f"{place} *= {one(3)};",
            f"{place} /= {one(2)};", f"{place} %= {one(7)};",
            f"{place} &= {one(6)};", f"{place} |= {one(8)};",
            f"{place} ^= {one(5)};", f"{place} <<= {one(2)};",
            f"{place} >>= {one(1)};",
            f"if ({place} <= {one(40)}) {{ {acc} = {acc} + 1; }}",
            f"{acc} = {acc} + int(~{place} & {one(255)});"]


def incdec(op: str, place: str, acc: str = "r") -> list[str]:
    core = {"pre_inc": f"++{place}", "post_inc": f"{place}++",
            "pre_dec": f"--{place}", "post_dec": f"{place}--"}[
                op.removesuffix("_use")]
    if op.endswith("_use"):
        return [f"{acc} = {acc} + ({core}) * 3;"]
    return [f"{core};"]


# ------------------------------ failing operations on nested places
#
# An index past the end (the length, length + 1) or before it (-1), and a
# last in-range index as the control, read, written and compound-assigned,
# on every kind of place an index reaches: a local array, a field, a
# nested field, the outer and the inner index of a two-level array, an
# array of objects, an array reference parameter, an array by-value
# parameter, a method on the object, a vector item's array, a heap
# object's array, a vector and a string. And ordinary operations that
# fail (division and remainder by zero, add/sub/mul overflow, narrowing,
# shift range), with the failing operand read from the same nested place,
# each with an `ok` operand as the control. Indexes come through id() so
# they are not constant. Keys:
#   <place>/<op>/<operand>/failop/one/function

FO_PLACES = ["local", "field", "nested", "outer", "inner", "objs",
             "param_ref", "param_val", "method", "item", "heap", "vec",
             "str"]
# Every compound assignment, bitwise not and the comparisons, on the
# indexed place.
FO_COMPOUND = {"c_sub": "-= 3", "c_mul": "*= 3", "c_div": "/= 2",
               "c_mod": "%= 2", "c_and": "&= 6", "c_or": "|= 8",
               "c_xor": "^= 5", "c_shl": "<<= 2", "c_shr": ">>= 1"}
FO_INDEX_OPS = (["read", "write", "compound"] + INC_OPS + list(FO_COMPOUND)
                + ["bnot", "cmp_le", "logic"])
FO_ARITH_OPS = ["div0", "mod0", "add_ovf", "sub_ovf", "mul_ovf", "narrow",
                "shl_range", "shr_range", "inc_ovf", "dec_ovf",
                "postinc_ovf", "postdec_ovf",
                # Compound assignments with the failing operand.
                "cdiv0", "cmod0", "csub_ovf", "cadd_ovf", "cmul_ovf",
                "cshl_range", "cshr_range", "cand", "cor", "cxor"]
FO_OPERANDS = ["len", "len1", "neg1", "last", "fail", "ok"]


def fo_cases() -> list[Case]:
    return [Case(p, o, k, "use", "failop", "one")
            for p in FO_PLACES for o in FO_INDEX_OPS + FO_ARITH_OPS
            for k in FO_OPERANDS]


def render_fo(case: Case, n: int) -> tuple[list[str], str]:
    pl, op, k = case.shape, case.value, case.designator
    index_op = op in FO_INDEX_OPS
    if index_op != (k in ("len", "len1", "neg1", "last")):
        raise NotApplicable("index operands go with index operations")
    if pl == "str" and (not index_op or op not in ("read", "write")):
        raise NotApplicable("a string element is a char; no compound char "
                            "arithmetic without a constant")
    if pl in ("method",) and op != "read" and index_op:
        raise NotApplicable("the method only reads")
    I, N2 = f"Fo_{n}", f"Fn_{n}"
    decls = [f"constexpr int id_{n}(int k) {{ return k; }}",
             f"export class {N2} {{ public: mut int z = 1; mut int[3] arr = "
             f"{{1, 2, 3}}; constexpr {N2}() {{}} }};",
             f"export class {I} {{ public: mut int a = 4; mut int[3] arr = "
             f"{{1, 2, 3}}; mut {N2} in{{}}; constexpr {I}() {{}} "
             f"constexpr int at(int k) {{ return this.arr[k]; }} }};"]
    kv = {"len": 3, "len1": 4, "neg1": -1, "last": 2}.get(k, 1)
    ki = f"id_{n}({kv})"
    setup: list[str] = []
    # place(e): the element at index expression e.
    if pl == "local":
        setup, place = ["mut int[3] a = {1, 2, 3};"], lambda e: f"a[{e}]"
    elif pl == "field":
        setup, place = [f"mut {I} s{{}};"], lambda e: f"s.arr[{e}]"
    elif pl == "nested":
        setup, place = [f"mut {I} s{{}};"], lambda e: f"s.in.arr[{e}]"
    elif pl == "outer":
        setup = ["mut int[3][3] a = {{1, 2, 3}, {4, 5, 6}, {7, 8, 9}};"]
        place = lambda e: f"a[{e}][1]"
    elif pl == "inner":
        setup = ["mut int[3][3] a = {{1, 2, 3}, {4, 5, 6}, {7, 8, 9}};"]
        place = lambda e: f"a[1][{e}]"
    elif pl == "objs":
        setup = [f"mut {I}[3] a = {{{I}(), {I}(), {I}()}};"]
        place = lambda e: f"a[{e}].a"
    elif pl in ("param_ref", "param_val", "method"):
        setup = ["mut int[3] a = {1, 2, 3};"] if pl != "method" else \
            [f"mut {I} s{{}};"]
        place = lambda e: f"x[{e}]"
    elif pl == "item":
        setup = [f"mut std::vector<{I}> v{{}};", f"v.push_back({I}());"]
        place = lambda e: f"v[0u64].arr[{e}]"
    elif pl == "heap":
        setup = [f"mut std::unique_ptr<{I}> h = std::make_unique<{I}>();"]
        place = lambda e: f"h->arr[{e}]"
    elif pl == "vec":
        setup = ["mut std::vector<int> v{};", "v.push_back(1);",
                 "v.push_back(2);", "v.push_back(3);"]
        place = lambda e: f"v[uint64_t({e})]"
    else:
        setup = ['mut std::string v = std::string("abc");']
        place = lambda e: f"v[uint64_t({e})]"
    elem = (lambda e: f"int(uint8_t({place(e)}))") if pl == "str" else place
    if index_op:
        stmts = {"read": [f"r = r + {elem(ki)};"],
                 "write": ([f"{place(ki)} = 'z';"] if pl == "str"
                           else [f"{place(ki)} = 7;"]),
                 "compound": ([f"{place(ki)} = char(uint8_t({place(ki)}) + uint8_t(1));"] if pl == "str"
                              else [f"{place(ki)} += 7;"])}.get(op)
        if stmts is None and op in FO_COMPOUND:
            stmts = [f"{place(ki)} {FO_COMPOUND[op]};"]
        elif stmts is None and op == "bnot":
            # Through a temporary: `h->arr[i] = ~h->arr[i]` is GTI-S2017.
            stmts = [f"int t_ = ~{place(ki)};", f"{place(ki)} = t_;",
                     f"r = r + (~{elem(ki)} & 255);"]
        elif stmts is None and op == "cmp_le":
            stmts = [f"if ({elem(ki)} <= 2) {{ r = r + 1; }}",
                     f"if (!({elem(ki)} <= 0)) {{ r = r + 2; }}"]
        elif stmts is None and op == "logic":
            stmts = [f"if (((({elem(ki)} & 1) | 4) ^ 2) != 0 && !(r > 9) || r <= 0) "
                     "{ r = r + 5; }"]
        if stmts is None:
            stmts = incdec(op, place(ki))
    else:
        V = {
            "div0": (("0", "5"), lambda P: f"100 / {P}"),
            "mod0": (("0", "5"), lambda P: f"100 % {P}"),
            "add_ovf": (("2147483647", "5"), lambda P: f"{P} + 1"),
            "sub_ovf": (("0 - 2147483647", "5"), lambda P: f"{P} - 2"),
            "mul_ovf": (("65536", "5"), lambda P: f"{P} * 65536"),
            "narrow": (("300", "5"), lambda P: f"int(int8_t({P}))"),
            "shl_range": (("40", "3"), lambda P: f"1 << {P}"),
            "shr_range": (("40", "3"), lambda P: f"64 >> {P}"),
            "inc_ovf": (("2147483647", "5"), lambda P: f"++{P}"),
            "dec_ovf": (("0 - 2147483647 - 1", "5"), lambda P: f"--{P}"),
            "postinc_ovf": (("2147483647", "5"), lambda P: f"{P}++"),
            "postdec_ovf": (("0 - 2147483647 - 1", "5"), lambda P: f"{P}--"),
        }.get(op)
    if not index_op and V is None:
        # Compound assignment: (place value, operand if failing, if ok).
        pv, bad, good, sym = {
            "cdiv0": ("100", "0", "5", "/="), "cmod0": ("100", "0", "5", "%="),
            "csub_ovf": ("0 - 2147483647", "2", "1", "-="),
            "cadd_ovf": ("2147483647", "1", "0", "+="),
            "cmul_ovf": ("65536", "65536", "2", "*="),
            "cshl_range": ("1", "40", "3", "<<="),
            "cshr_range": ("64", "40", "3", ">>="),
            "cand": ("13", "0 - 1", "6", "&="), "cor": ("13", "0 - 1", "6", "|="),
            "cxor": ("13", "0 - 1", "6", "^="),
        }[op]
        P1 = place(f"id_{n}(1)")
        stmts = [f"{P1} = {pv};",
                 f"{P1} {sym} id_{n}({bad if k == 'fail' else good});",
                 f"r = r + {P1};"]
    elif not index_op:
        V, expr = V
        val = V[0] if k == "fail" else V[1]
        P1 = place(f"id_{n}(1)")
        stmts = [f"{P1} = {val};", f"r = r + ({expr(P1)});"]
    tail = ([f"r = r + {elem(f'id_{n}(0)')} + {elem(f'id_{n}(2)')};"]
            if pl != "method" else [])
    if pl in ("param_ref", "param_val"):
        mode = "mut int[3]& x" if pl == "param_ref" else "mut int[3] x"
        decls.append(f"constexpr int f_{n}({mode}) {{ mut int r = 0; "
                     + " ".join(stmts + tail) + " return r; }")
        body = setup + ["mut int r = 0;", f"r = r + f_{n}(a);",
                        "r = r + a[0] * 1000;"]
    elif pl == "method":
        body = setup + ["mut int r = 0;", f"r = r + s.at({ki});"]
    else:
        body = setup + ["mut int r = 0;"] + stmts + tail
    return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(body)
                   + "\n  return r;\n}")

# ------------------------------------------------------ language constructs
#
# Control flow, lambdas, operator overloads, static and private members,
# generics and packs (lang_cases.py), each completing (ok) and with a
# write past the end of a fixed array after the construct (fail). Keys:
#   <construct>/<ok|fail>/x/one/lang/one/function


def lang_cases() -> list[Case]:
    import lang_cases as LC
    return [Case(name, v, "x", "one", "lang", "one")
            for name in LC.LANG for v in ("ok", "fail")]


def render_lang(case: Case, n: int) -> tuple[list[str], str]:
    import lang_cases as LC
    decls, body = LC.LANG[case.shape]
    decls = [d.replace("{n}", str(n)) for d in decls]
    body = body.replace("{n}", str(n))
    decls.append(f"constexpr int lk_{n}(int k) {{ return k; }}")
    tail = (f" mut int[3] q_ = {{1, 2, 3}}; q_[lk_{n}(3)] = 1; r = r + q_[0];"
            if case.value == "fail" else "")
    return decls, f"constexpr int h_{n}() {{\n  {body}{tail}\n  return r;\n}}"


# ------------------------------------------------- operations never reached
#
# For each operation either engine refuses or fails on, the source case's
# helper becomes dz_<n>() and is called only when a gate read at run time
# (through a call and a mutable local, so it is not a constant) is 1.
# unreached: the gate is 0, so the operation never runs; both engines
# must complete with equal steps (a refusal that is only reached at run
# time must not refuse the macro up front). reached: the gate is 1; the
# result must equal the source case's. guard: the gate is checked in a
# loop that runs three times and opens on the last. Keys:
#   <source>/<unreached|reached|guard>/dz/one/dormant/one/function

DZ_SOURCES = {
    # Refused by native, completed by the interpreter.
    "line1": "b_nested/bits_f32/sub_store/before/btypes/pointer/function",
    "line1_ptrid": "pi_rec_arr/ref_local/eq_direct/const/ptrid/ref_first/function",
    "line1_iter": "array/int/begin/call/stdops/one/function",
    "local_storage": "pl_rec/none/eq/call_only/ptrlife/saved/function",
    "local_storage_dr": "rec/local/constref/direct/derefref/one/function",
    "deref_nonstatic": "i32/heap/mutref/direct/derefref/one/function",
    "deref_payload": "b_local/pay/cycle/before/btypes/pointer/function",
    "item_write": "item/rec/pop_push/write/vecitem/one/function",
    "text_producer": "sv/payload/constref/passed/derefref/one/function",
    "sv_size": "sv/local/read/direct/derefref/one/function",
    "owner_alloc": "tr_own/leaf/clone/idx/tree/one/function",
    "scalar_op": "objs/compound/last/use/failop/one/function",
    "resize": "item/rec/resize_down/cmp/vecitem/one/function",
    "ctor_n": "vector/plain/ctor_n/call/stdops/one/function",
    # Refused (or rejected) by both.
    "make_arg": "unique_ptr/plain/make_arg/call/stdops/one/function",
    "make_arg_dtor": "unique_ptr/dtor/make_arg/call/stdops/one/function",
    "str_swap": "string/char/swap/call/stdops/one/function",
    "opt_clone": "optional/int/clone/call/stdops/one/function",
    # Failed by the interpreter at run time.
    "past_end_read": "local/read/len/use/failop/one/function",
    "past_end_write": "field/write/len1/use/failop/one/function",
    "past_end_inc": "field/post_inc/len/use/failop/one/function",
    "before_start": "inner/compound/neg1/use/failop/one/function",
    "vec_past_end": "vec/write/len/use/failop/one/function",
    "div0": "nested/div0/fail/use/failop/one/function",
    "add_ovf": "heap/add_ovf/fail/use/failop/one/function",
    "inc_ovf": "item/inc_ovf/fail/use/failop/one/function",
    "narrow": "local/narrow/fail/use/failop/one/function",
    "shift": "objs/shl_range/fail/use/failop/one/function",
    "stale_heap": "item/rec/reset_loop/cmp/vecitem/one/function",
}
DZ_GATES = ["unreached", "reached", "guard"]


def dz_cases() -> list[Case]:
    return [Case(src, g, "dz", "one", "dormant", "one")
            for src in DZ_SOURCES for g in DZ_GATES]


def _case_of(key: str) -> Case:
    parts = key.split("/")
    return Case(parts[0], parts[1], parts[2], parts[3], parts[4], parts[5])


def render_dz(case: Case, n: int) -> tuple[list[str], str]:
    src, gate = case.shape, case.value
    decls, helper = render_plain(_case_of(DZ_SOURCES[src]), n)
    head = f"constexpr int h_{n}()"
    if helper.count(head) != 1:
        raise NotApplicable("the source helper is not h_<n>()")
    helper = helper.replace(head, f"constexpr int dz_{n}()")
    decls = decls + [helper,
                     f"constexpr int gk_{n}(int k) {{ return k; }}"]
    if gate == "guard":
        body = ["mut int r = 0;", "mut int i = 0;",
                "while (i < 3) {",
                f"  mut int g = gk_{n}(i);",
                f"  if (g == 2) {{ r = r + dz_{n}(); }} else {{ r = r + 1; }}",
                "  i = i + 1;", "}", "return r;"]
    else:
        body = [f"mut int g = gk_{n}({1 if gate == 'reached' else 0});",
                f"if (g == 1) {{ return dz_{n}(); }}", "return 7;"]
    return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(body)
                   + "\n}")


# ----------------------------------------------- pointers to nested places
#
# A pointer to a nested place: a path of fields (f) and objects in arrays
# (o) ending at an int field (v) or an int array element (e), depth 1 to 3
# in every mix and a few at depth 5. The root is a local, a vector item, a
# heap object, an enum payload (formed through the case binding) or a
# local reached through a reference parameter. The pointer is formed and
# left, read, written, compared with a fresh pointer to a sibling, compared
# with a fresh pointer formed through a reference to the parent, or passed
# on; before that the root's scope may end, the whole root or the first
# level may be reassigned, or the owning binding moved from (the local,
# the vector, the unique_ptr, the enum; moving a single level is not
# allowed, std::move takes whole bindings). After the scope ends or the
# owner moves, compares use a second root `keep` and nothing reads the old
# root. Keys:
#   <path>/<root>/<op>/<end>/nest/one/function

NE_PATHS = (["v", "e"] + [a + t for a in "fo" for t in ("v", "e")]
            + [a + b + t for a in "fo" for b in "fo" for t in ("v", "e")]
            + ["ffffe", "ooooe", "fofov"])
NE_ROOTS = ["local", "item", "heap", "payload", "ref"]
NE_OPS = ["form", "read", "write", "cmp_sib", "cmp_parent", "pass",
          "rec_arrow", "rec_star", "rec_bind", "rec_pass"] + INC_PAIRS + [
              "cmpd"]
NE_ENDS = ["none", "scope", "re_whole", "re_mid", "mv_whole"]


def ne_cases() -> list[Case]:
    return [Case(p, r, o, e, "nest", a)
            for p in NE_PATHS for r in NE_ROOTS for o in NE_OPS
            for e in NE_ENDS for a in NE_ADDR]


# How the address is formed: "one" passes the place to a reference
# parameter that returns &z; "amp" writes & directly on the whole place
# path (native's line 1 refuses some of these, never the reference form).
NE_ADDR = ["one", "amp"]


def render_ne(case: Case, n: int) -> tuple[list[str], str]:
    path, root, op, end = (case.shape, case.value, case.designator,
                           case.timing)
    nav, term = path[:-1], path[-1]
    if end.endswith("_mid") and not nav:
        raise NotApplicable("no middle level")
    if op == "form" and end == "none":
        pass
    d = len(nav)
    Lv = [f"Ln{k}_{n}" for k in range(d + 1)]
    decls = []
    for k in range(d, -1, -1):
        mem = (f"mut int v = {10 * k + 1}; mut int[3] e = "
               f"{{{10 * k + 2}, {10 * k + 3}, {10 * k + 4}}}; ")
        if k < d:
            nx = Lv[k + 1]
            mem += (f"mut {nx} f{{}}; mut {nx}[2] o = {{{nx}(), {nx}()}}; ")
        decls.append(f"export class {Lv[k]} {{ public: {mem}"
                     f"constexpr {Lv[k]}() {{}} }};")
    L0, M = Lv[0], f"Nm_{n}"
    step = {"f": ".f", "o": ".o[1]"}
    navs = "".join(step[c] for c in nav)
    tp = {"v": ".v", "e": ".e[1]"}[term]
    sib = {"v": ".e[0]", "e": ".e[2]"}[term]
    amp = case.later == "amp"

    def take(place):
        return (f"unsafe {{ return &{place}; }}" if amp
                else f"return adr_{n}({place});")
    decls += [
        f"constexpr int* adr_{n}(mut int& z) {{ unsafe {{ return &z; }} }}",
        f"constexpr int rd_{n}(int* q) {{ unsafe {{ return *q; }} }}",
        f"constexpr int* pa_{n}(mut {L0}& r) {{ {take(f'r{navs}{tp}')} }}",
        f"constexpr int* ps_{n}(mut {L0}& r) {{ {take(f'r{navs}{sib}')} }}",
        f"constexpr int* pp_{n}(mut {L0}& r) {{ mut {Lv[d]}& pr = r{navs}; "
        f"{take(f'pr{tp}')} }}",
        f"constexpr int tv_{n}(mut {L0}& r) {{ return r{navs}{tp}; }}"]
    rec = op.startswith("rec_")
    if rec:
        # A pointer to the innermost record level, its field v named
        # p->v, (*p).v, through a bound reference, or *p passed on.
        if root == "payload":
            raise NotApplicable("the payload form returns an int pointer")
        if term == "e":
            raise NotApplicable("a record pointer ignores the last step")
        Ld = Lv[d]
        decls += [f"constexpr {Ld}* pq_{n}(mut {L0}& r) {{ mut {Ld}& pr = "
                  f"r{navs}; unsafe {{ return &pr; }} }}",
                  f"constexpr int fq_{n}(mut {Ld}& x) {{ x.v += 1; "
                  "return x.v; }"]
    if root == "payload":
        decls.insert(0, f"export enum class {M} {{ none, has({L0} b) }};")
        decls.append(f"constexpr int* pm_{n}(mut {M}& m, int w) {{ "
                     f"switch (m) {{ case {M}::has(mut auto& b): {{ "
                     f"if (w == 0) {{ return pa_{n}(b); }} if (w == 1) {{ "
                     f"return ps_{n}(b); }} if (w == 2) {{ return pp_{n}(b); }}"
                     f" return nullptr; }} default: {{ return nullptr; }} }} }}")
        decls.append(f"constexpr int tm_{n}(mut {M}& m) {{ switch (m) {{ "
                     f"case {M}::has(mut auto& b): {{ return tv_{n}(b); }} "
                     "default: { return 99; } } }")
    # How each root is declared, named, formed from and ended.
    if root in ("local", "ref"):
        decl, R = [f"mut {L0} s{{}};"], "s"
    elif root == "item":
        decl = [f"mut std::vector<{L0}> v{{}};", f"v.push_back({L0}());",
                f"v.push_back({L0}());"]
        R = "v[1u64]"
    elif root == "heap":
        decl, R = [f"mut std::unique_ptr<{L0}> h = std::make_unique<{L0}>();"], "(*h)"
    else:
        decl, R = [f"mut {M} m = {M}::has({L0}());"], None

    def fresh(w, rt=R, mname="m"):
        if root == "payload":
            return f"pm_{n}({mname}, {w})"
        if rec and w == 0:
            # A record pointer; the ref root forms it through the
            # reference parameter, like its int pointers.
            if amp and root != "ref":
                return f"&{rt}{navs}" if navs else f"&{rt}"
            return f"pq_{n}({rt})"
        if root == "ref" or w != 0:
            return f"{['pa', 'ps', 'pp'][w]}_{n}({rt})"
        if amp:
            return f"&{rt}{navs}{tp}"
        return f"adr_{n}({rt}{navs}{tp})"
    body = ["mut int r = 0;"]
    kdecl = [x.replace(" s{}", " keep{}").replace(" v{}", " kv{}")
             .replace("v.push", "kv.push").replace(" h =", " kh =")
             .replace(" m =", " km =") for x in decl]
    krt = {"local": "keep", "ref": "keep", "item": "kv[1u64]",
           "heap": "(*kh)", "payload": None}[root]
    if end == "mv_whole":
        own = {"local": "s", "ref": "s", "item": "v", "heap": "h",
               "payload": "m"}[root]
        body += kdecl + decl + [f"mut int* p = {fresh(0)};",
                                f"auto t_ = std::move({own});"]
        cmp_rt, cmp_m = krt, "km"
    elif end == "scope":
        kdecl = [x.replace(" s{}", " keep{}").replace(" v{}", " kv{}")
                 .replace("v.push", "kv.push").replace(" h =", " kh =")
                 .replace(" m =", " km =") for x in decl]
        krt = {"local": "keep", "ref": "keep", "item": "kv[1u64]",
               "heap": "(*kh)", "payload": None}[root]
        body += kdecl + ["mut int k_ = 1;", f"mut int* p = adr_{n}(k_);",
                         "{"] + ["  " + x for x in decl] + \
            [f"  p = {fresh(0)};", "}"]
        cmp_rt, cmp_m = krt, "km"
    else:
        body += decl + [f"mut int* p = {fresh(0)};"]
        cmp_rt, cmp_m = R, "m"
        if root == "payload":
            mid = (f"switch (m) {{ case {M}::has(mut auto& b): {{ "
                   f"b{step[nav[0]] if nav else ''} = {Lv[1] if nav else L0}(); "
                   "break; } default: { break; } }")
        body += {
            "none": [],
            "re_whole": ([f"m = {M}::has({L0}());"] if root == "payload"
                         else [f"{R} = {L0}();"]),
            "re_mid": ([mid] if root == "payload"
                       else [f"{R}{step[nav[0]] if nav else ''} = "
                             f"{Lv[1] if nav else L0}();"]),
        }[end]
    body += {
        "form": [],
        "read": ["unsafe { r = r + *p; }"],
        "write": ["unsafe { *p = 9; }", "r = r + 1;"],
        "cmp_sib": [f"if ({fresh(1, cmp_rt, cmp_m)} == p) {{ r = r + 10; }} "
                    "else { r = r + 20; }"],
        "cmp_parent": [f"if ({fresh(2, cmp_rt, cmp_m)} == p) {{ r = r + 10; "
                       "} else { r = r + 20; }"],
        "pass": [f"r = r + rd_{n}(p);"],
        "rec_arrow": ["unsafe { r = r + p->v; p->v = 9; p->v += 2; "
                      "r = r + p->v; }"],
        "rec_star": ["unsafe { r = r + (*p).v; (*p).v = 9; (*p).v += 2; "
                     "r = r + (*p).v; }"],
        "rec_bind": [f"unsafe {{ mut {Lv[d]}& b_ = *p; r = r + b_.v; "
                     "b_.v = 9; b_.v += 2; r = r + b_.v; }"],
        "rec_pass": [f"unsafe {{ r = r + fq_{n}(*p); }}"],
        **{o: ["unsafe { " + " ".join(incdec(o, "*p")) + " }"]
           for o in INC_PAIRS},
        "cmpd": ["unsafe { " + " ".join(compound_seq("*p")) + " }"],
    }[op]
    if rec:
        body = [x.replace(f"mut int* p = adr_{n}(k_);",
                          f"mut {Lv[d]}* p = nullptr;")
                .replace("mut int* p = ", f"mut {Lv[d]}* p = ") for x in body]
    if end not in ("scope", "mv_whole"):
        body += ([f"r = r + tm_{n}(m) * 100;"] if root == "payload"
                 else [f"r = r + tv_{n}({R}) * 100;"])
    body += ["return r;"]
    if amp:
        # A direct & needs an unsafe block where the pointer is formed.
        fixed = []
        for x in body:
            y = x.strip()
            ind = x[:len(x) - len(x.lstrip())]
            m_ = re.match(r"mut (\w+\*) p = (&.*);$", y)
            if m_:
                fixed += [ind + f"mut {m_.group(1)} p = nullptr;",
                          ind + f"unsafe {{ p = {m_.group(2)}; }}"]
            elif y.startswith("p = &"):
                fixed.append(ind + f"unsafe {{ {y} }}")
            else:
                fixed.append(x)
        body = fixed
    return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(body)
                   + "\n}")

# ------------------------------------------ pointers to types with cleanup
#
# A raw pointer to a value whose type has cleanup: a string, a vector of
# int, a unique_ptr to int, a class with a counting destructor, and classes
# holding a string or a counting-destructor class. The destructor adds one
# to a counter that outlives everything, so a double or missing cleanup
# changes the result even when the steps match. The value lives in a
# local, a heap object, a vector item or a field; through the pointer a
# field is read, a const and a mut method called, a new value assigned
# (also from a constructor that fails part way), the value moved out (a
# member swap with an empty value: std::move takes only whole bindings and
# fields, never *p), two pointees swapped (member swap; for the classes a
# swap_with that exchanges fields), or *p passed by value (a clone, where
# the type has one) and by reference. The dead_ ops destroy the pointee
# (its scope ends, its cleanup runs) while p remains, then read through p,
# compare p with a pointer to a live value, or assign through p (which
# must not run the dead value's cleanup a second time).
# Keys:
#   <type>/<host>/<op>/use/clean/one/function

CL_TYPES = ["string", "vecint", "uptr", "dtor", "hold_str", "hold_dtor"]
CL_HOSTS = ["local", "heap", "item", "field"]
CL_OPS = ["read_field", "call_const", "call_mut", "assign", "assign_fail",
          "move_out", "swap", "pass_val", "pass_ref", "dead_read",
          "dead_cmp", "dead_assign", "write_field", "compound_field",
          "dead_write"]
# How the pointee is named: "one" writes (*p).m / *p, "arrow" p->m, "bind"
# binds `mut T& r_ = *p;` first and names r_. Only the spelling differs.
CL_NAMING = ["one", "arrow", "bind"]


def cl_cases() -> list[Case]:
    return [Case(t, h, o, "use", "clean", nm)
            for t in CL_TYPES for h in CL_HOSTS for o in CL_OPS
            for nm in CL_NAMING]


def render_cl(case: Case, n: int) -> tuple[list[str], str]:
    ty, host, op = case.shape, case.value, case.designator
    if op == "move_out" and ty not in ("string", "uptr"):
        raise NotApplicable("only a member swap can move out through *p")
    if op == "swap" and ty == "vecint":
        raise NotApplicable("vector has no member swap")
    if op == "pass_val" and ty != "string":
        raise NotApplicable("only string clones; *p cannot be moved")
    naming = case.later
    if op in ("write_field", "compound_field", "dead_write") and ty not in (
            "dtor", "hold_str", "hold_dtor"):
        raise NotApplicable("no public int field to write")
    D, HS, HD, F = f"Cd_{n}", f"Chs_{n}", f"Chd_{n}", f"Cf_{n}"
    decls = [f"constexpr int* adr_{n}(mut int& z) {{ unsafe {{ return &z; }} }}",
             f"export class {D} {{ public: mut int* cnt = nullptr; mut int a = 3; "
             f"constexpr {D}() {{}} constexpr {D}(mut int* c, int k) : cnt(c), "
             f"a(k) {{}} {D}({D}& o) = delete; {D}({D}&& o) = default; "
             f"~{D}() {{ if (cnt != nullptr) {{ unsafe {{ *cnt = *cnt + 1; }} }} }} "
             f"constexpr int get() {{ return a; }} "
             f"constexpr void bump() mut {{ a = a + 1; }} "
             f"constexpr void swap_with(mut {D}& o) mut {{ mut int* c = cnt; "
             f"int k = a; cnt = o.cnt; a = o.a; o.cnt = c; o.a = k; }} }};"]
    if ty == "hold_str":
        decls.append(f"export class {HS} {{ public: mut int a = 3; mut std::string s "
                     f"= std::string(\"ab\"); constexpr {HS}() {{}} "
                     f"constexpr {HS}(int k) : a(k) {{}} "
                     f"constexpr int get() {{ return a + int(s.size()); }} "
                     f"constexpr void bump() mut {{ s.push_back('x'); }} "
                     f"constexpr void swap_with(mut {HS}& o) mut {{ s.swap(o.s); "
                     f"int k = a; a = o.a; o.a = k; }} }};")
    if ty == "hold_dtor":
        decls.append(f"export class {HD} {{ public: mut {D} d{{}}; mut int a = 3; "
                     f"constexpr {HD}() {{}} constexpr {HD}(mut int* c, int k) : "
                     f"d({D}(c, k)), a(k) {{}} "
                     f"constexpr int get() {{ return a + d.a; }} "
                     f"constexpr void bump() mut {{ d.bump(); }} "
                     f"constexpr void swap_with(mut {HD}& o) mut {{ "
                     f"d.swap_with(o.d); int k = a; a = o.a; o.a = k; }} }};")
    T, mk, fld, cget, cmut = {
        "string": ("std::string", lambda k: f'std::string("{"abcdefgh"[:k]}")',
                   lambda x: f"int({x}.size())", lambda x: f"int({x}.find('b'))",
                   lambda x: f"{x}.push_back('z')"),
        "vecint": ("std::vector<int>", lambda k: f"vi_{n}({k})",
                   lambda x: f"int({x}.size())",
                   lambda x: f"({x}.empty() ? 0 : 1)",
                   lambda x: f"{x}.push_back(7)"),
        "uptr": ("std::unique_ptr<int>", lambda k: f"std::make_unique<int>({k})",
                 lambda x: f"(*{x})", lambda x: f"({x} ? 1 : 0)",
                 lambda x: f"{x}.reset()"),
        "dtor": (D, lambda k: f"{D}(adr_{n}(cn), {k})", lambda x: f"{x}.a",
                 lambda x: f"{x}.get()", lambda x: f"{x}.bump()"),
        "hold_str": (HS, lambda k: f"{HS}({k})", lambda x: f"{x}.a",
                     lambda x: f"{x}.get()", lambda x: f"{x}.bump()"),
        "hold_dtor": (HD, lambda k: f"{HD}(adr_{n}(cn), {k})", lambda x: f"{x}.d.a",
                      lambda x: f"{x}.get()", lambda x: f"{x}.bump()"),
    }[ty]
    # A digest of a value that may be moved from or reset.
    dig = {"string": lambda x: f"int({x}.size())",
           "vecint": lambda x: f"int({x}.size())",
           "uptr": lambda x: f"({x} ? *{x} : 50)",
           "dtor": lambda x: f"{x}.a", "hold_str": lambda x: f"{x}.get()",
           "hold_dtor": lambda x: f"{x}.a"}[ty]
    if ty == "vecint":
        decls.append(f"constexpr std::vector<int> vi_{n}(int k) {{ "
                     "mut std::vector<int> v{}; mut int i = 0; "
                     "while (i < k) { v.push_back(i); i = i + 1; } return v; }")
    decls.append(f"constexpr {T} mkf_{n}(mut int* cn_, int z) {{ "
                 f"mut int cn = 0; {T} t = {mk(4).replace('adr_' + str(n) + '(cn)', 'cn_')}; "
                 f"mut int q = 10 / z; return t; }}")
    decls.append(f"constexpr int fv_{n}({T} x) {{ return {fld('x')}; }}")
    decls.append(f"constexpr int fr_{n}(mut {T}& x) {{ {cmut('x')}; "
                 f"return {fld('x')}; }}")
    if host == "field":
        decls.append(f"export class {F} {{ public: mut {T} f; mut {T} g; "
                     f"constexpr {F}({T} x, {T} y) : f(std::move(x)), "
                     f"g(std::move(y)) {{}} }};")
    if host == "local":
        setup = [f"mut {T} x = {mk(2)};", f"mut {T} y = {mk(3)};"]
        A, B2 = "x", "y"
    elif host == "heap":
        setup = [f"mut std::unique_ptr<{T}> x = std::make_unique<{T}>({mk(2)});",
                 f"mut std::unique_ptr<{T}> y = std::make_unique<{T}>({mk(3)});"]
        A, B2 = "(*x)", "(*y)"
    elif host == "item":
        setup = [f"mut std::vector<{T}> v{{}};", f"v.push_back({mk(2)});",
                 f"v.push_back({mk(3)});"]
        A, B2 = "v[0u64]", "v[1u64]"
    else:
        setup = [f"mut {F} s = {F}({mk(2)}, {mk(3)});"]
        A, B2 = "s.f", "s.g"
    use = {
        "read_field": [f"r = r + {fld('(*p)')};"],
        "call_const": [f"r = r + {cget('(*p)')};"],
        "call_mut": [f"{cmut('(*p)')};", f"r = r + {dig('(*p)')};"],
        "assign": [f"*p = {mk(5)};", f"r = r + {dig('(*p)')};"],
        "assign_fail": [f"*p = mkf_{n}(adr_{n}(cn), zero);",
                        f"r = r + {dig('(*p)')};"],
        "move_out": ([f"mut {T} t = std::string();"] if ty == "string"
                     else [f"mut {T} t = nullptr;"])
                    + ["(*p).swap(t);", f"r = r + {dig('t')} * 3 + {dig('(*p)')};"],
        "swap": [("(*p).swap(*q);" if ty in ("string", "uptr")
                  else "(*p).swap_with(*q);"),
                 f"r = r + {dig('(*p)')} * 10 + {dig('(*q)')};"],
        "pass_val": [f"r = r + fv_{n}((*p).clone());"],
        "pass_ref": [f"r = r + fr_{n}(*p);"],
        "write_field": ["(*p).a = 9;", f"r = r + {dig('(*p)')};"],
        "compound_field": ["(*p).a += 4;", f"r = r + {dig('(*p)')};"],
    }.get(op, [])

    def name(lines):
        """Respell *p / *q for the naming axis."""
        if naming == "one":
            return lines
        if naming == "arrow":
            out = [x.replace("(*p).", "p->").replace("(*q).", "q->")
                   for x in lines]
            if out == lines:
                raise NotApplicable("no member access to spell with ->")
            if any("*p" in x or "*q" in x for x in out):
                raise NotApplicable("the op names the whole pointee")
            return out
        # Only the pointee expressions: (*p).m, and *p as an operand. A
        # call's own parenthesis (swap(*q), fr_n(*p)) stays, and only a
        # whole-word s_ asks for the second binding.
        def respell(x):
            for v, b in (("p", "r_"), ("q", "s_")):
                x = re.sub(rf"\(\*{v}\)(?=[.])", b, x)
                x = re.sub(rf"(?<![\w)])\*{v}\b", b, x)
            return x
        out = [respell(x) for x in lines]
        pre = [f"mut {T}& r_ = *p;"] + (
            [f"mut {T}& s_ = *q;"] if any(re.search(r"\bs_\b", x) for x in out)
            else [])
        return pre + out
    if not op.startswith("dead_"):
        use = name(use)
    if op.startswith("dead_"):
        body = ["mut int cn = 0;", "mut int r = 0;", f"mut {T} live = {mk(7)};",
                f"mut {T}* p = nullptr;", "{"]
        body += ["  " + x for x in setup]
        body += [f"  unsafe {{ p = &{A}; }}", "}"]
        if op == "dead_cmp":
            if naming != "one":
                raise NotApplicable("a compare does not name the pointee")
            body += [f"mut {T}* q = nullptr;", "unsafe { q = &live; }",
                     "if (p == q) { r = r + 1; } else { r = r + 2; }"]
        else:
            u = name({"dead_read": [f"r = r + {fld('(*p)')};"],
                      "dead_assign": [f"*p = {mk(5)};"],
                      "dead_write": ["(*p).a = 9;"]}[op])
            body += ["unsafe {"] + ["  " + x for x in u] + ["}", "r = r + 3;"]
        body += [f"r = r * 100 + {dig('live')};", "return r * 100 + cn;"]
        return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(body)
                       + "\n}")
    body = ["mut int cn = 0;", "mut int zero = 0;", "mut int r = 0;", "{"]
    body += ["  " + x for x in setup]
    body += [f"  mut {T}* p = nullptr;", f"  mut {T}* q = nullptr;",
             f"  unsafe {{ p = &{A}; q = &{B2}; }}", "  unsafe {"]
    body += ["    " + x for x in use]
    body += ["  }", f"  r = r * 100 + {dig(A)} * 10 + {dig(B2)};", "}",
             "return r * 100 + cn;"]
    return decls, (f"constexpr int h_{n}() {{\n  " + "\n  ".join(body)
                   + "\n}")

# ------------------------------------------------ the copy-first variant
#
# --copy-first rewrites every call that passes *p (p a raw pointer the
# case declares) as a whole argument into `auto cfN_ = *p;` on the line
# before and a call with cfN_. Only multi-line bodies are rewritten; a case
# with nothing to rewrite is not applicable. It tells which refusals are
# only the reference bound to *p.

COPY_FIRST = False
_PTR_DECL = re.compile(r"\b(?:mut\s+)?[\w:<>]+\*\s+(\w+)\s*=")
_DEREF_ARG = re.compile(r"\b(\w+)\((?:\*(\w+)|\(\*(\w+)\))\)")


def copy_first(decls: list[str], helper: str) -> tuple[list[str], str]:
    ptrs = set(_PTR_DECL.findall("\n".join(decls + [helper])))
    k = itertools.count()
    changed = False

    def fix(src: str) -> str:
        nonlocal changed
        out = []
        for line in src.split("\n"):
            pre: list[str] = []
            if "constexpr" in line or _PTR_DECL.search(line):
                out.append(line)
                continue

            def sub(m):
                q = m.group(2) or m.group(3)
                if q not in ptrs or line[:m.start()].endswith("::"):
                    return m.group(0)
                v = f"cf{next(k)}_"
                pre.append(f"auto {v} = *{q};")
                return f"{m.group(1)}({v})"
            new = _DEREF_ARG.sub(sub, line)
            ind = line[:len(line) - len(line.lstrip())]
            out += [ind + q for q in pre] + [new]
            changed = changed or bool(pre)
        return "\n".join(out)
    d2 = [fix(d) for d in decls]
    h2 = fix(helper)
    if not changed:
        raise NotApplicable("no call passes *p")
    return d2, h2


# Axis values every head so far refuses natively up front, for samples that
# should mostly run (rulings G5 and G6, and A's listed refusals).
KNOWN_REFUSED = {"value": {"f32", "f64", "enum", "string_view", "pointer",
                           "payload"},
                 "later": {"older_ref"}, "designator": {"refparam"}}


def random_sample(cases: list[Case], n: int, seed: int,
                  skip_known: bool) -> list[Case]:
    """A seeded uniform sample of the applicable product, independent of
    any earlier result."""
    pool = [c for c in cases if not (skip_known and any(
        getattr(c, a) in vs for a, vs in KNOWN_REFUSED.items()))]
    return random.Random(seed).sample(pool, min(n, len(pool)))


# ------------------------------------------------------------ selection

def all_cases() -> list[Case]:
    return [Case(*c) for c in itertools.product(*AXES.values())]


def pairwise(cases: list[Case], seed: int = 20261216) -> list[Case]:
    """A greedy pairwise cover of the given (applicable) cases."""
    rng = random.Random(seed)

    def pairs(c: Case):
        v = [getattr(c, a) for a in AXIS_NAMES]
        return {(i, v[i], j, v[j]) for i in range(len(v))
                for j in range(i + 1, len(v))}

    todo = set().union(*(pairs(c) for c in cases))
    chosen: list[Case] = []
    pool = list(cases)
    while todo:
        sample = rng.sample(pool, min(400, len(pool)))
        best = max(sample, key=lambda c: len(pairs(c) & todo))
        gain = pairs(best) & todo
        if not gain:  # sample missed; scan for any uncovered pair
            best = next(c for c in pool if pairs(c) & todo)
            gain = pairs(best) & todo
        todo -= gain
        chosen.append(best)
    return chosen


BENIGN = [Case("rec2", "i32", "direct", "before", "none", "read"),
          Case("rec2", "i32", "direct", "before", "destroy", "reconstruct"),
          Case("rec2", "i32", "direct", "before", "move_field", "sibling"),
          Case("rec2", "i32", "field1", "before", "take", "reconstruct"),
          Case("scalar", "i32", "direct", "before", "take", "reconstruct"),
          Case("rec2", "i32", "direct", "before", "none", "scope_exit",
               "block")]


def anchors(cases: list[Case], per: int = 3) -> list[Case]:
    """For each axis value, the applicable cases closest to a benign
    program, so that every value gets a case expected to complete."""
    def badness(c: Case) -> int:
        return min(sum(getattr(c, a) != getattr(b, a) for a in AXIS_NAMES)
                   for b in BENIGN)
    out: list[Case] = []
    for a, vs in AXES.items():
        for v in vs:
            mine = sorted((c for c in cases if getattr(c, a) == v),
                          key=lambda c: (badness(c), c.key))
            out += [c for c in mine[:per] if c not in out]
    return out


def coverage_gaps(chosen: list[Case], results: dict) -> list[str]:
    """Axis values with no case that compiled and completed in the
    interpreter: such a value tests nothing."""
    gaps = []
    for a, vs in AXES.items():
        for v in vs:
            if not any(getattr(c, a) == v and c.key in results
                       and results[c.key]["interpreter"]["exec"]
                       and results[c.key]["interpreter"]["exec"][1] == 0
                       for c in chosen):
                gaps.append(f"{a}={v}")
    return gaps


def tail_sample(key: str, steps: int, args) -> set[int]:
    """A seeded few budgets from the last TAIL_WINDOW steps of one case."""
    if not args.tail_sample:
        return set()
    lo = max(1, steps - args.tail_window)
    rng = random.Random(f"{args.seed}:{key}")
    pool = list(range(lo, steps))
    return set(rng.sample(pool, min(args.tail_sample, len(pool))))


REFUSAL_NUMBER = re.compile(r"\d+")


def refusal_groups(results: dict) -> dict[str, list[str]]:
    """Native refusals grouped by their message, numbers elided."""
    groups: dict[str, list[str]] = collections.defaultdict(list)
    for k, r in results.items():
        if r["class"] not in ("native-refuses",
                              "native-refuses-interpreter-fails"):
            continue
        msg = next((NT.reason(d, PRODUCT_TEXTS) for d in r["native"]["diag"] if NT.is_native_failure(d, PRODUCT_TEXTS)),
                   r["native"]["diag"][0] if r["native"]["diag"] else
                   "no execution and no message")
        groups[REFUSAL_NUMBER.sub("N", msg)].append(k)
    return dict(sorted(groups.items(), key=lambda kv: -len(kv[1])))


# --------------------------------------------------------------- harness

TEMPLATE_HEAD = """export module library;
import std.syntax;
import std.memory;
import std.string;
import std.string_view;
import std.vector;
import std.array;
import std.algorithm;
import std.numeric;
import std.utility;
constexpr std::string digits(int v) {
  mut std::string s{};
  mut int n = v;
  if (n < 0) { n = 0 - n; s.push_back('-'); }
  mut std::string r{};
  std::string_view table = "0123456789";
  if (n == 0) { r.push_back('0'); }
  while (n > 0) { r.push_back(table[uint64_t(n % 10)]); n = n / 10; }
  mut int i = int(r.size()) - 1;
  while (i >= 0) { s.push_back(r[uint64_t(i)]); i = i - 1; }
  return s;
}
"""

EXEC = re.compile(r"macro-execution engine=(\w+) steps=(\d+) failure=(\d+) "
                  r"function=(\d+) block=(\d+) instruction=(\d+)")
REQ = re.compile(r"macro-request request=(\d+) .*?name=(m_\d+) .*steps=(\d+)")
REQ_ENGINE = re.compile(r" engine=(\w+)")
# A forced native request the host could not run (a worker deadline, a
# spawn failure, a lost or externally killed worker, a host link failure):
# printed instead of its macro-execution record. Nothing ran, so it is
# never compared; every tool counts it as not run.
HOST_UNAVAILABLE = re.compile(r"^macro-host-unavailable (.*)$", re.M)


def host_unavailable(err: str) -> int:
    """macro-host-unavailable records in a whole trace."""
    return len(HOST_UNAVAILABLE.findall(err))


# Compiles of this process with a macro-host-unavailable record, owned by
# a request or not, and those host-unavailable again when rerun alone
# (host_rerun.py; verifier V44).
HOST_SEEN = H.FIRST
HOST_AGAIN = H.AGAIN
# Appended to a compile's trace by compile_unit after its rerun alone.
RERUN = re.compile(r"^pd-host-rerun again=([01])$", re.M)
DIAG = re.compile(r"(main|library)\.gti:(\d+):\d+: error\[([A-Z0-9-]+)\]: (.*)")
FULL_NOTE = re.compile(r"[\w.-]+\.gti:\d+:\d+: note: |note: ")
STOP = re.compile(r"library\.gti:(\d+):(\d+): note: Evaluation stopped here\.")


def syntax_macro_input(helper: str) -> str | None:
    """The macro input of a syntax case, from its `// input: ...` line."""
    m = re.search(r"^// input: (.*)$", helper, re.M)
    return m.group(1) if m else None


@dataclass
class Unit:
    """A batch of rendered helpers compiled together."""
    ids: list[int]
    decls: dict[int, list[str]]
    helpers: dict[int, str]
    lib_lines: dict[int, tuple[int, int]] = field(default_factory=dict)
    main_lines: dict[int, int] = field(default_factory=dict)

    def write(self, where: Path, runtime: bool = False,
              only: list[int] | None = None, bare: bool = False,
              macros: bool = True) -> None:
        """bare: the macro discards the helper's value, so the request ends
        where the helper does (budget sweeps reach its cleanup). macros
        False writes an ordinary program: the helpers called at run time,
        with no procedural macro at all."""
        ids = only if only is not None else self.ids
        where.mkdir(parents=True, exist_ok=True)
        head = TEMPLATE_HEAD
        # Only batches that use them import optional and span, so every
        # other batch's program is unchanged.
        used = " ".join(d for i in ids for d in self.decls[i]) + " ".join(
            self.helpers[i] for i in ids if hasattr(self, "helpers"))
        for mod in ("optional", "span", "functional", "panic"):
            if f"std::{mod}" in used or (mod == "span" and "as_span" in used) \
                    or (mod == "functional" and "_callable<" in used) \
                    or (mod == "panic" and "std::runtime_panic" in used):
                head = head.replace("import std.array;\n",
                                    f"import std.array;\nimport std.{mod};\n", 1)
        out = [head]
        seen: set[str] = set()
        line = head.count("\n") + 1
        self.lib_lines = {}
        for i in ids:
            start = line
            for d in self.decls[i]:
                if d in seen:
                    continue
                if d.startswith(("export enum", "constexpr int sc_",
                                 "constexpr std::string mkstr",
                                 "constexpr std::vector<int> mkvec")) \
                        or d in B_SHARED:
                    seen.add(d)
                out.append(d + "\n")
                line += d.count("\n") + 1
            text = (self.helpers[i] + "\n"
                    f"export int r_{i}() {{ return h_{i}(); }}\n")
            syntax_input = syntax_macro_input(self.helpers[i])
            if macros and syntax_input is not None:
                # A syntax case: the macro hands its input tokens to
                # hs_<i>, which builds the expansion.
                text += (f"export #macro(proc) std::syntax::expr m_{i}("
                         "std::syntax::tokens input) {\n"
                         f"  return hs_{i}(input);\n}}\n")
            elif macros:
                text += (
                    f"export #macro(proc) std::syntax::expr m_{i}("
                    "std::syntax::tokens input) {\n"
                    + (f"  auto v_ = h_{i}();\n"
                       "  return std::syntax::parse(std::syntax::literal("
                       "\"0\", std::syntax::location(input, 0u64, 1u64)));"
                       "\n}\n" if bare else
                       "  return std::syntax::parse(std::syntax::literal("
                       f"digits(h_{i}()).view(), "
                       "std::syntax::location(input, 0u64, 1u64)));\n}\n"))
            out.append(text)
            line += text.count("\n")
            self.lib_lines[i] = (start, line - 1)
        self.lib_text = "".join(out)
        (where / "library.gti").write_text(self.lib_text)
        main = ['import "library.gti";', "import std.io;", "int main() {"]
        self.main_lines = {}
        for i in ids if macros else []:
            self.main_lines[i] = len(main) + 1
            si = syntax_macro_input(self.helpers[i])
            main.append(f"  std::println(m_{i}!({{{si or ''}}}));")
        if runtime or not macros:
            for i in ids:
                main.append(f"  std::println(r_{i}());")
        main += ["  return 0;", "}"]
        (where / "main.gti").write_text("\n".join(main) + "\n")


# The driver's exit code for a command-line usage error (sysexits EX_USAGE):
# the compiler ran nothing, so the run is "not run", never a result.
USAGE_EXIT = 64
STEPS_DEFAULT = re.compile(r"--constexpr-steps <n>\s+[^\n(]*\(default: (\d+)\)")
_DEFAULT_STEPS: dict[str, int] = {}


def default_steps(gti: Path) -> int:
    """The build's own default --constexpr-steps, as its --help states it.
    Never assume one: main raised it from 2^20 to 2^25, and an offset taken
    from the old figure passed negative limits that both engines refused
    alike (verifier V33)."""
    key = str(gti)
    if key not in _DEFAULT_STEPS:
        p = subprocess.run([key, "--help"], capture_output=True, text=True,
                           timeout=120)
        m = STEPS_DEFAULT.search(p.stdout + p.stderr)
        if not m:
            raise RuntimeError(f"{gti} --help states no --constexpr-steps default")
        _DEFAULT_STEPS[key] = int(m.group(1))
    return _DEFAULT_STEPS[key]


def request_offset(gti: Path, budget: int) -> int:
    """The steps a compile at the default limit charged before the request
    that was granted `budget`: --constexpr-steps offset + k grants it k."""
    off = default_steps(gti) - budget
    if off < 0:
        raise RuntimeError(f"request budget {budget} exceeds {gti}'s default "
                           f"limit {default_steps(gti)}")
    return off


def host_why(o: dict) -> str:
    if o.get("host_again"):
        return (f"native did not finish (host unavailable again when rerun alone: "
                f"{o['host_unavailable']})")
    return f"native macro host unavailable ({o['host_unavailable']})"


def not_run(o: dict, traced: bool = True, engine: str | None = None) -> str | None:
    """Why an outcome is not a run of the engine, or None. A usage error
    or (on a traced build) a request with no execution trace compared equal
    to its twin would hide that nothing ran. With `engine`, the request and
    its execution record must both name that engine, and an aot run may
    hold no interpreter run (verifier V33: a compiler that ran the
    interpreter whenever aot was asked for made every point "equal")."""
    if o.get("rc") == USAGE_EXIT:
        return f"usage error (exit {USAGE_EXIT})"
    if o.get("host_unavailable"):
        return host_why(o)
    if traced and o.get("exec") is None:
        return "no macro-execution trace"
    if traced and engine is not None:
        if (got := o.get("engines")) != [engine, engine]:
            return f"records name engines {got}, not {engine}"
        if engine != "interpreter" and o.get("runs"):
            return f"{o['runs']} interpreter run(s) under {engine}"
        if engine == "aot" and o["exec"][0] > 0 and not o.get("workers"):
            # Verifier V37: every native run that took a step had a worker;
            # a trace relabelled aot with the interpreter's runs removed
            # has none.
            return "aot run with steps and no macro-worker record"
    return None


def count_limit_run(tool: str, engine: str, ran: bool) -> None:
    """One step-limit run in the ledger named by PD_LIMIT_LEDGER (the gate
    sets one per part; verifier V38): whether its records were verified as
    a run of `engine`. One short append is one write, so threads and
    processes may share the file."""
    if path := os.environ.get("PD_LIMIT_LEDGER"):
        with open(path, "a") as f:
            f.write(f"{tool} {engine} {'ran' if ran else 'not-run'}\n")


def engine_wrong(o: dict, engine: str) -> str | None:
    """Why a side that made a request is not a run of ENGINE, whether or
    not it has an execution record (verifier V33, V37, V40): its request
    or execution names another engine or none, an aot request holds an
    interpreter run, or an aot execution that took a step has no worker.
    None for a side that made no request. A request the native host could
    not run (macro-host-unavailable) is never a run of either engine."""
    if o.get("host_unavailable"):
        return host_why(o)
    if o.get("budget") is None and o.get("exec") is None:
        return None
    got = o.get("engines") or [None]
    if any(e != engine for e in got) or len(got) != (1 if o.get("exec") is None else 2):
        return f"records name engines {got}, not {engine}"
    if engine != "interpreter" and o.get("runs"):
        return f"{o['runs']} interpreter run(s) under {engine}"
    if engine == "aot" and o.get("exec") is not None and o["exec"][0] > 0 and not o.get("workers"):
        return "aot run with steps and no macro-worker record"
    return None


def missing_workers(err: str) -> int:
    """aot executions that took a step with no macro-worker record for
    their request (verifier V37), over a whole trace."""
    missing, current, workers = 0, None, set()
    for line in err.splitlines():
        if m := re.match(r"macro-request request=(\d+) ", line):
            current = m.group(1)
        elif m := re.match(r"macro-worker request=(\d+) ", line):
            workers.add(m.group(1))
        elif m := re.match(r"macro-execution engine=aot steps=(\d+) ", line):
            if int(m.group(1)) > 0 and current not in workers:
                missing += 1
            current = None
    return missing


def compile_unit(gti: Path, where: Path, engine: str, steps: int | None,
                 emit_binary: bool, log: Path, extra_env: dict | None = None) -> tuple[int, str]:
    if steps is not None and steps < 1:
        raise ValueError(f"--constexpr-steps {steps} is not a limit")
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1", **(extra_env or {}))
    cmd = [str(gti), "--progress=never", "--color=never", "--error-limit",
           "0", "main.gti"]
    cmd += ["-o", "prog"] if emit_binary else ["--emit-mir", "-o",
                                                "/dev/null"]
    if steps is not None:
        cmd += ["--constexpr-steps", str(steps)]
    try:
        p, again = H.run(cmd, cwd=where, env=env, timeout=600,
                         label=f"{where} {engine} steps={steps}")
        rc, err = p.returncode, p.stderr
        if again is not None:
            # The point was rerun alone (verifier V44): its outcome says
            # whether the native host failed again.
            err += f"\npd-host-rerun again={int(again)}\n"
    except subprocess.TimeoutExpired as e:
        rc, err = -999, (e.stderr or b"").decode(errors="replace") \
            if isinstance(e.stderr, bytes) else (e.stderr or "")
    with log.open("a") as f:
        f.write(f"$ {engine} steps={steps} {' '.join(cmd)}\nrc={rc}\n{err}\n")
    return rc, err


def parse(err: str, unit: Unit) -> dict[int, dict]:
    """Per-case execution, requested budget and caller diagnostics."""
    out: dict[int, dict] = {}
    current, current_id = None, None
    for line in err.splitlines():
        if m := REQ.match(line):
            current = int(m.group(2)[2:])
            info = out.setdefault(current, {})
            info["budget"] = int(m.group(3))
            # Which engine ran it (verifier V33): the request's, the
            # execution record's, and any interpreter run inside it.
            info["engines"] = [(e.group(1) if (e := REQ_ENGINE.search(line)) else None)]
            info["runs"] = 0
            info["workers"] = 0
            current_id = m.group(1)
        elif line.startswith("macro-run ") and current is not None:
            out[current]["runs"] += 1
        elif line.startswith(f"macro-worker request={current_id} ") and current is not None:
            # A native run's worker (verifier V37: the forged trace has none).
            out[current]["workers"] += 1
        elif (m := HOST_UNAVAILABLE.match(line)) and current is not None:
            # In place of the execution record: the request never ran.
            out[current]["host_unavailable"] = m.group(1)
            current = None
        elif (m := EXEC.match(line)) and current is not None:
            out[current]["exec"] = tuple(int(x) for x in m.groups()[1:])
            out[current]["engines"].append(m.group(1))
            current = None
    if (rr := RERUN.search(err)) and rr.group(1) == "1":
        for info in out.values():
            if info.get("host_unavailable"):
                info["host_again"] = True
    by_line = {v: k for k, v in unit.main_lines.items()}
    lib = getattr(unit, "lib_text", "").split("\n")
    last = None
    full_owner = None
    for line in err.splitlines():
        m = DIAG.search(line)
        # The full message of each case (V9 addition): its error line and
        # every note after it, with file, line and column, verbatim from
        # the file name on; compared with main's own build (R4).
        if m or "error[" in line:
            full_owner = (by_line.get(int(m.group(2)))
                          if m and m.group(1) == "main" else None)
            if full_owner is not None:
                out.setdefault(full_owner, {}).setdefault("full", []).append(
                    line[m.start():])
        elif full_owner is not None and (n := FULL_NOTE.search(line)):
            out[full_owner]["full"].append(line[n.start():])
        if m:
            last = None
        if m and m.group(1) == "main" and int(m.group(2)) in by_line:
            i = by_line[int(m.group(2))]
            last = i
            out.setdefault(i, {}).setdefault("diag", []).append(
                f"{m.group(3)}: {m.group(4)}")
        elif (s := STOP.search(line)) and last is not None \
                and "stop" not in out[last]:
            # Where evaluation stopped, as source text (the statement from
            # the reported column, case numbers removed): comparable across
            # programs whose blocks are numbered differently.
            ln, col = int(s.group(1)), int(s.group(2))
            text = lib[ln - 1][col - 1:] if 0 < ln <= len(lib) else ""
            out[last]["stop"] = re.sub(r"_\d+\b", "_N", text.split(";")[0])
    return out


def library_errors(err: str, unit: Unit) -> dict[int, str]:
    """Helpers the compiler rejects: an error in the library (or in the
    standard library, traced back through its notes to a helper), or a
    caller error saying the helper's instance failed semantic analysis."""
    bad: dict[int, str] = {}
    by_line = {v: k for k, v in unit.main_lines.items()}

    def helper_at(ln: int) -> int | None:
        for i, (a, b) in unit.lib_lines.items():
            if a <= ln <= b:
                return i
        return None

    pending: str | None = None
    for line in err.splitlines():
        m = DIAG.search(line)
        if m:
            what = f"{m.group(3)}: {m.group(4)}"
            if m.group(1) == "library":
                i = helper_at(int(m.group(2)))
                if i is not None:
                    bad.setdefault(i, what)
                pending = None
            elif m.group(1) == "main":
                pending = None
                if "failed semantic analysis" in m.group(4):
                    i = by_line.get(int(m.group(2)))
                    if i is not None:
                        bad.setdefault(i, what)
            continue
        e = re.search(r"error\[([A-Z0-9-]+)\]: (.*)", line)
        if e:
            pending = f"{e.group(1)}: {e.group(2)} (in {line.split(':')[0].rsplit('/', 1)[-1]})"
            continue
        n = re.search(r"library\.gti:(\d+):\d+: note:", line)
        if n and pending:
            i = helper_at(int(n.group(1)))
            if i is not None:
                bad.setdefault(i, pending)
                pending = None
    return bad


TERMINATED = re.compile(r"procedural worker for macro '(m_\d+)' failed "
                        r"during (\w+): (.*)")


def outcome(info: dict | None, rc: int, err: str) -> dict:
    info = info or {}
    t = TERMINATED.search(err)
    terminated = rc == -999 or bool(t)
    return {"exec": info.get("exec"), "diag": info.get("diag", []),
            "rc": rc, "full": info.get("full", []),
            "engines": info.get("engines"), "runs": info.get("runs"),
            "workers": info.get("workers"),
            "host_unavailable": info.get("host_unavailable"),
            "host_again": info.get("host_again", False),
            "stop": info.get("stop"),
            "budget": info.get("budget"), "terminated": terminated,
            "termination": t.group(0) if t else None}


DESTRUCTION_FAILURE = "Constant destruction requires an available source body"


KIB = "known-interpreter-bug"
KIB_HEAP = "known-interpreter-bug-heap-partial-move"
KIB_PAYLOAD = "known-interpreter-bug-payload-reassign"
KIB_PTR_ARRAY = "known-interpreter-bug-pointer-array"
# Shapes holding an array of int*, where the interpreter's pointer-array
# bug applies; every such row also needs its i32 twin to match.
PTR_ARRAY_SHAPES = ("array", "array1", "array_in_rec")
KIB_CLASSES = (KIB, KIB_HEAP, KIB_PAYLOAD, KIB_PTR_ARRAY)


def known_interpreter_failure(i: dict, case: "Case") -> str | None:
    """The known interpreter bug class a case belongs to, by the
    coordinator's rulings, or None. Each also needs native's value to equal
    the compiled program's (verify_native_values).

    known-interpreter-bug: assignment to a moved-from value or record. The
      interpreter fails in the helper itself (function 2 of the unit; the
      helper is the macro's only callee): 1 with the missing destruction
      body, or 3 when a moved-from unique_ptr is reassigned.
    known-interpreter-bug-heap-partial-move: after `auto y =
      std::move(p->f)` on a heap object, the interpreter fails with 3 on
      any later use of p, inside unique_ptr::operator->, or at scope exit
      with no later use.
    known-interpreter-bug-payload-reassign: a payload enum moved out and
      then assigned (`auto g = std::move(e); e = ...`, or moved into an
      argument); the interpreter fails with 3 in the helper.
    """
    ie = i["exec"]
    if case.operation == "heapclass":
        if case.designator in HEAP_PARTIAL_MOVES:
            return KIB_HEAP if ie[1] == 3 else None
        if case.designator != "move_ptr_reassign":
            return None
        owner = True
    elif case.operation == "ptrlife":
        # A record array moved out whole and then assigned: the
        # interpreter fails with 1 in the helper, destroying the
        # moved-from elements at the reassignment.
        if case.value != "move_whole" or case.shape == "pl_int":
            return None
        return KIB if ie[1] == 1 and ie[2] == 2 and any(
            DESTRUCTION_FAILURE in d for d in i["diag"]) else None
    elif case.value in ("pointer", "pointer_cmp") \
            and case.shape in PTR_ARRAY_SHAPES:
        return KIB_PTR_ARRAY if ie[1] == 2 \
            and any(PROFILE_FAILURE in d for d in i["diag"]) else None
    elif case.operation == "btypes":
        if case.value == "ptr" and case.shape in B_POINTER_ARRAYS:
            return KIB_PTR_ARRAY if ie[1] == 2 \
                and any(PROFILE_FAILURE in d for d in i["diag"]) else None
        if case.designator not in B_MOVED_FROM or case.value != "pay":
            return None
        return KIB_PAYLOAD if ie[1] in (3, 5) and ie[2] == 2 else None
    elif case.operation in ("ordinary", "loopbody"):
        forms = MOVED_FROM_FORMS if case.operation == "ordinary" \
            else LOOP_MOVED_FROM
        if case.designator not in forms:
            return None
        if case.value == "payload":
            # Failure 5 (the interpreter's cleanup reads the vacated value)
            # only for the whole moved-from enum then reassigned.
            whole = case.designator in ("moved_reassign", "pass_move",
                                        "move_reassign_k1")
            ok = (3, 5) if whole else (3,)
            if ie[1] in ok and ie[2] == 2:
                return KIB_PAYLOAD
            # A record holding payloads, moved from and reassigned, fails
            # like any other moved-from record (below).
        owner = case.value == "owner"
    else:
        return None
    if ie[2] != 2:
        return None
    if ie[1] == 1:
        return KIB if any(DESTRUCTION_FAILURE in d for d in i["diag"]) \
            else None
    return KIB if ie[1] == 3 and owner else None


def classify(i: dict, a: dict, case: "Case | None" = None) -> str:
    # A record from another engine, or naming none, is not a run of the
    # engine asked for (verifier V33); it blocks.
    # Verifier V40 (RESULT): on every side that made a request, with or
    # without an execution record.
    # A request the native host could not run is not a run (A's
    # 864d3ad0e); it blocks before any other class.
    if any(o.get("host_again") for o in (i, a)):
        # Host-unavailable again when rerun alone (verifier V44): a fault.
        return "native-did-not-finish"
    if any(o.get("host_unavailable") for o in (i, a)):
        return "host-unavailable"
    for o, engine in ((i, "interpreter"), (a, "aot")):
        if "engines" in o and engine_wrong(o, engine):
            return "wrong-engine"
    if a["exec"] is None and a.get("terminated"):
        return "worker-terminated"
    # Verifier V40: a request with no execution record is never equal to
    # another; "both-unstaged" is only for requests never made.
    if any(o["exec"] is None and o.get("budget") is not None for o in (i, a)) \
            and i["exec"] is None and a["exec"] is None:
        return "request-without-execution"
    if i["exec"] is None:
        if a["exec"] is None and i["diag"] and i["diag"] == a["diag"]:
            # Rejected before either engine ran, with the same message: a
            # compiler gap common to both, reported but not an engine
            # difference.
            return "both-unstaged"
        return "interpreter-missing"
    if a["exec"] is None:
        # A real refusal has an execution record ([0, 1, 0, 0, 0] in every
        # one of 18,259 past refusals) and a "procedural host:" message;
        # a native side with none ran nothing that can be compared.
        return ("request-without-execution" if a.get("budget") is not None
                else "native-not-run")
    if any(NT.is_native_failure(d, PRODUCT_TEXTS) for d in a["diag"]):
        # Either wording (native_texts): "does not support" and "could not
        # run", a native limit among them, or the one before Phase 7.
        # native-refuses counts only cases where native does less than the
        # interpreter; a refusal where the interpreter fails too is listed
        # on its own line.
        if i["exec"][1] != 0:
            return "native-refuses-interpreter-fails"
        return "native-refuses"
    ie, ae = i["exec"], a["exec"]
    if ie == ae and i["diag"] == a["diag"]:
        return "match"
    if ie[1] != 0 and ae[1] == 0:
        known = known_interpreter_failure(i, case) if case else None
        if known:
            # Provisional: the run-time check below confirms native's value
            # against the compiled program, or demotes it.
            return known
        return "native-accepts"
    return "native-fails-elsewhere"


UNSTAGED_COMPILER_ERROR = "error[GTI-B0001]"
STAGING_REFUSAL = ("GTI-S2124: The procedural closure could not be staged "
                   "as verified MIR.")
BOTH_REFUSE_STAGING = "both-refuse-staging"


def verify_unstaged(gti, where, unit, ids, case_of, results, log) -> None:
    """both-unstaged holds only for a compiler bug outside macros (the
    coordinator's ruling): the same helper, compiled alone as an ordinary
    program, must fail with GTI-B0001. Otherwise the case is
    interpreter-missing and fails the run."""
    for i in ids:
        r = results[case_of[i].key]
        plain = where / f"plain{i}"
        unit.write(plain, only=[i], macros=False)
        rc, err = compile_unit(gti, plain, "interpreter", None, True, log)
        if rc != 0 and UNSTAGED_COMPILER_ERROR in err:
            r["unstaged_check"] = "ordinary program fails with GTI-B0001"
        elif rc != 0 and "error[GTI-S" in err:
            # Not GTI at all: the test generator's mistake, reported so it
            # gets fixed, never counted as an engine result.
            first = next(l for l in err.splitlines() if "error[GTI-S" in l)
            r["class"] = "invalid-program"
            r["unstaged_check"] = "ordinary program rejected: " + first[-140:]
        elif rc == 0 and r["interpreter"]["diag"] and all(
                STAGING_REFUSAL in d for d in r["interpreter"]["diag"]):
            # Both engines refuse to stage it with the same diagnostic
            # (classify checked that) and ordinary code accepts it: a gap
            # in macro staging, outside phase 4, listed on its own line.
            r["class"] = BOTH_REFUSE_STAGING
            r["unstaged_check"] = "ordinary program compiles"
        else:
            r["class"] = "interpreter-missing"
            r["unstaged_check"] = (f"ordinary program rc={rc}, no GTI-B0001"
                                   if rc else "ordinary program compiles")


def verify_refusals_ordinary(gti, where, unit, ids, case_of, results,
                             log) -> None:
    """A native refusal of a phase 4 (b) value type is a finding if the same
    helper, compiled alone as an ordinary program, is accepted (the
    coordinator's rule): such cases become native-refuses-ordinary-accepts,
    which fails the run."""
    for i in ids:
        r = results[case_of[i].key]
        plain = where / f"plainref{i}"
        unit.write(plain, only=[i], macros=False)
        # Accepted by the language: the ordinary program builds verified
        # MIR. Whether its own backend can lower it is recorded apart.
        rc, err = compile_unit(gti, plain, "interpreter", None, False, log)
        if rc == 0:
            r["class"] = "native-refuses-ordinary-accepts"
            rc2, err2 = compile_unit(gti, plain, "interpreter", None, True,
                                     log)
            first = next((l for l in err2.splitlines() if "error[" in l), "")
            r["ordinary_check"] = (
                "ordinary program builds verified MIR; "
                + ("its backend lowers it" if rc2 == 0
                   else "its backend fails: " + first[-120:]))
        else:
            first = next((l for l in err.splitlines() if "error[" in l), "")
            r["ordinary_check"] = "ordinary program rejected: " + first[-120:]


# Families whose every case gets the repeat check; the rest are sampled.
REPEAT_ALL = ("loopit", "ptresc", "ptralias", "strops", "ints", "tree",
              "derefref", "vecitem", "stdops", "failop", "nest", "clean")


def repeat_selected(case: "Case", fraction: float) -> bool:
    """Every case of REPEAT_ALL, and a stable FRACTION of the rest."""
    if case.operation in REPEAT_ALL:
        return True
    h = int(hashlib.sha256(case.key.encode()).hexdigest()[:8], 16)
    return h < fraction * 0x100000000


def engine_values(gti, where, unit, ids, engine, subdir, log):
    """Each helper's macro value under ENGINE and the program's own
    run-time value, or None if the program does not build or run."""
    rt = where / subdir
    unit.write(rt, runtime=True, only=ids)
    rc, _ = compile_unit(gti, rt, engine, None, True, log)
    if rc != 0:
        return None
    p = subprocess.run([str(rt / "prog")], capture_output=True, text=True,
                       timeout=60)
    vals = p.stdout.split()
    if len(vals) != 2 * len(ids):
        return None
    return vals[:len(ids)], vals[len(ids):]


def value_divergence(gti, where, unit, ids, case_of, results, log) -> None:
    """Both engines completed with different step counts: record both
    macro values and the run value; a different native value is a
    native-value-diff."""
    nv = engine_values(gti, where, unit, ids, "aot", "div-native", log)
    iv = engine_values(gti, where, unit, ids, "interpreter",
                       "div-interpreter", log)
    for k, i in enumerate(ids):
        r = results[case_of[i].key]
        if nv is None or iv is None:
            r["value_check"] = "values unavailable (build or run failed)"
            continue
        r["native_value"], r["compile_value"], r["run_value"] = \
            nv[0][k], iv[0][k], iv[1][k]
        if nv[0][k] != iv[0][k]:
            r["class"] = "native-value-diff"
            r["value_check"] = "steps and value differ"
        else:
            r["value_check"] = "steps differ, value equal"


def verify_native_values(gti, where, unit, ids, case_of, results, log,
                         skip, demote_to="native-accepts",
                         subdir="kib-runtime") -> None:
    """Compile IDS as a run-time program with the native engine and require
    each macro's value to equal the program's own run-time value; demote
    the rest to DEMOTE_TO."""
    def demote(i, why):
        r = results[case_of[i].key]
        r["class"], r["kib_check"] = demote_to, why
    if skip:
        for i in ids:
            demote(i, "not verified (--no-runtime)")
        return
    rt = where / subdir
    unit.write(rt, runtime=True, only=ids)
    rc, err = compile_unit(gti, rt, "aot", None, True, log)
    if rc != 0:
        # One row the backend cannot build (an LLVM lowering gap) must not
        # take the batch's other rows down with it: build each row alone,
        # and demote only the rows that fail on their own, with their error.
        if len(ids) > 1:
            for i in ids:
                verify_native_values(gti, where, unit, [i], case_of, results,
                                     log, skip, demote_to,
                                     f"{subdir}-{i}")
            return
        first = next((l.split("error[", 1)[1][:140] for l in err.splitlines()
                      if "error[" in l), "")
        for i in ids:
            demote(i, f"native run-time build failed: {first}")
        return
    p = subprocess.run([str(rt / "prog")], capture_output=True, text=True,
                       timeout=60)
    vals = p.stdout.split()
    if len(vals) != 2 * len(ids):
        for i in ids:
            demote(i, f"run rc={p.returncode} printed {len(vals)}")
        return
    for k, i in enumerate(ids):
        r = results[case_of[i].key]
        r["native_value"], r["run_value"] = vals[k], vals[len(ids) + k]
        if vals[k] != vals[len(ids) + k]:
            demote(i, "native value differs from the compiled program")


# ------------------------------------------------------------------ main

def claim(out: Path) -> Path:
    """Take OUT for this run alone: two runs never share an output tree.

    Everything a run writes is under OUT, and the compiler stages its own
    procedural objects in a fresh mkdtemp directory, so separate OUT trees
    are all that concurrent runs need."""
    out.mkdir(parents=True, exist_ok=True)
    lock = out / ".running"
    while True:
        try:
            fd = os.open(lock, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        except FileExistsError:
            try:
                pid = int(lock.read_text() or 0)
                os.kill(pid, 0)
            except (ValueError, ProcessLookupError, FileNotFoundError):
                lock.replace(out / ".running.stale")
                continue
            except PermissionError:
                pass
            sys.exit(f"{out} is in use by process {pid}; pass another --out")
        os.write(fd, str(os.getpid()).encode())
        os.close(fd)
        return lock


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def run(args) -> int:
    out: Path = args.out
    lock = claim(out)
    try:
        return run_claimed(args, out)
    finally:
        lock.replace(out / ".finished")


B_FAMILIES = ("btypes", "ptrid", "bindref", "ptrlife", "ptresc", "ptralias",
              "loopit", "strops", "ints", "tree", "derefref",
              "vecitem", "stdops", "failop", "dormant", "lang")
# nest and clean are large and run as their own parts (--subset).


def select(args):
    """The universe, the applicable cases and the chosen cases for these
    options (shared by a run and --list-chosen, so the expected rows are
    computed independently of any run's output)."""
    universe = (all_cases() + pair_cases() + ordinary_cases() + heap_cases()
                + loop_cases() + b_cases() + pi_cases() + br_cases()
                + pl_cases() + pe_cases() + pa_cases() + li_cases()
                + so_cases() + in_cases() + tr_cases() + dr_cases()
                + vi_cases() + sd_cases() + fo_cases() + ne_cases() + cl_cases()
                + dz_cases() + lang_cases())
    na: dict[str, str] = {}
    candidates: list[tuple[Case, list[str], str]] = []
    rendered: dict[Case, tuple[list[str], str]] = {}
    for c in universe:
        try:
            rendered[c] = render(c, 0)
        except NotApplicable as e:
            na[c.key] = str(e)
    applicable_cases = [c for c in universe if c in rendered]
    pairs = [c for c in applicable_cases if c.shape.startswith("pair_")]
    plain = [c for c in applicable_cases
             if c.operation in ("ordinary", "heapclass", "loopbody")]
    loops = [c for c in plain if c.operation == "loopbody"]
    btypes = [c for c in applicable_cases
              if c.operation in B_FAMILIES]
    singles = [c for c in applicable_cases
               if c not in set(pairs) and c not in set(plain)
               and c.operation not in B_FAMILIES]
    if getattr(args, "operation", None):
        # Every applicable row of one family (the final profile's coverage
        # parts, verifier V6 finding 2).
        chosen = [c for c in applicable_cases if c.operation in args.operation]
    elif args.random:
        # The loop-body family joins the random pool; pairwise and its
        # rounds keep to the single-object product.
        chosen = random_sample(singles + loops + btypes, args.random,
                               args.seed,
                               not args.include_known)
    elif args.pairs:
        chosen = pairs
    elif args.ordinary:
        chosen = plain
    elif args.btypes:
        chosen = btypes
    elif args.deepen:
        # Every one-axis neighbour of each case that did not match.
        prior = {}
        for f in args.deepen:
            prior.update(json.loads(f.read_text())["results"])
        seeds = [Case(*k.split("/")) for k, r in prior.items()
                 if r["class"] not in ("match", "native-refuses")]
        app = set(applicable_cases)
        wanted = []
        for c in seeds:
            for a, vs in AXES.items():
                for v in vs:
                    n = Case(**{**asdict(c), a: v})
                    if n in app and n.key not in prior and n not in wanted:
                        wanted.append(n)
        chosen = wanted
        if args.sample and len(chosen) > args.sample:
            chosen = random.Random(args.seed).sample(chosen, args.sample)
    elif args.cases:
        wanted = set(args.cases)
        chosen = [c for c in applicable_cases if c.key in wanted]
        missing = wanted - {c.key for c in chosen}
        if missing:
            raise SystemExit(f"lifetimes: not applicable or unknown: "
                             f"{sorted(missing)}")
    else:
        chosen = pairwise(singles, args.seed)
        chosen += [c for c in anchors(singles) if c not in chosen]
        if args.limit:
            chosen = chosen[:args.limit]
    if args.fraction:
        # A seeded share of whatever was selected, in selection order.
        keep = set(random.Random(f"{args.seed}:fraction").sample(
            range(len(chosen)), round(len(chosen) * args.fraction)))
        chosen = [c for k, c in enumerate(chosen) if k in keep]
    return universe, applicable_cases, chosen, na, rendered


def run_claimed(args, out: Path) -> int:
    log = out / "compile.log"
    gti = args.gti.resolve()
    universe, applicable_cases, chosen, na, rendered = select(args)
    print(f"universe {len(universe)}, applicable {len(applicable_cases)}, "
          f"chosen {len(chosen)}", flush=True)
    results: dict[str, dict] = {}
    skipped: dict[str, str] = {}
    swept = {c.key for c in chosen}
    if args.sweep_count and args.sweep_count < len(chosen):
        swept = {c.key for c in random.Random(f"{args.seed}:sweep").sample(
            chosen, args.sweep_count)}
    batches = [chosen[k:k + args.batch]
               for k in range(0, len(chosen), args.batch)]

    def do_batch(bi: int, batch: list[Case]) -> None:
        where = out / "batches" / f"b{bi:03d}"
        ids = list(range(bi * 1000, bi * 1000 + len(batch)))
        case_of = dict(zip(ids, batch))
        decls, helpers = {}, {}
        for i, c in case_of.items():
            decls[i], helpers[i] = render(c, i)
        unit = Unit(ids, decls, helpers)
        live = list(ids)
        # Drop helpers the compiler rejects; some errors only surface once
        # an earlier helper's are gone, so allow many rounds.
        for _ in range(40):
            unit.write(where, only=live)
            rc, err = compile_unit(gti, where, "interpreter", None, False,
                                   log)
            bad = library_errors(err, unit)
            if not bad:
                break
            for i, why in bad.items():
                skipped[case_of[i].key] = why
            live = [i for i in live if i not in bad]
            if not live:
                return
        else:
            for i in live:
                skipped[case_of[i].key] = "batch never compiled cleanly"
            return
        interp = parse(err, unit)
        rc_n, err_n = compile_unit(gti, where, "aot", None, False, log)
        native = parse(err_n, unit)
        terminated = bool(TERMINATED.search(err_n))
        if terminated:  # isolate: rerun each case alone with native
            native = {}
            for i in live:
                solo = where / f"solo{i}"
                unit.write(solo, only=[i])
                rc1, e1 = compile_unit(gti, solo, "aot", None, False, log)
                o = outcome(parse(e1, unit).get(i), rc1, e1)
                native[i] = o
                unit.write(where, only=live)
        for i in live:
            iv = outcome(interp.get(i), 0, "")
            av = native[i] if terminated else outcome(native.get(i), 0, "")
            results[case_of[i].key] = {"interpreter": iv, "native": av,
                                       "class": classify(iv, av, case_of[i]),
                                       "id": i,
                                       "batch": str(where)}
        # Run-time check of everything both engines accepted.
        ok = [i for i in live
              if results[case_of[i].key]["class"] == "match"
              and results[case_of[i].key]["interpreter"]["exec"][1] == 0]
        # A known interpreter bug counts only if native's value is right:
        # compile the run-time program with the native engine and compare
        # its compile-time value with the program's own run-time value.
        unstaged = [i for i in live
                    if results[case_of[i].key]["class"] == "both-unstaged"]
        if unstaged:
            verify_unstaged(gti, where, unit, unstaged, case_of, results,
                            log)
        brefs = [i for i in live
                 if results[case_of[i].key]["class"] == "native-refuses"
                 and case_of[i].value in B_TYPES]
        if brefs:
            verify_refusals_ordinary(gti, where, unit, brefs, case_of,
                                     results, log)
        # Every native accept gets its value checked against the compiled
        # program, in every family: an accept is never benign unchecked.
        bacc = [i for i in live
                if results[case_of[i].key]["class"] == "native-accepts"]
        if bacc:
            # Still failing; the value check says whether native is right.
            verify_native_values(gti, where, unit, bacc, case_of, results,
                                 log, args.no_runtime,
                                 demote_to="native-value-diff",
                                 subdir="bacc-runtime")
        # Native run again on a sample, and on every row that did not match
        # (a ruling may accept it only if native ran twice alike): its
        # tuple must not change.
        again = [i for i in live
                 if results[case_of[i].key]["class"] != "match"
                 or (args.repeat and repeat_selected(case_of[i], args.repeat))]
        if again:
            rep_dir = where / "repeat"
            unit.write(rep_dir, only=again)
            rc_r, err_r = compile_unit(gti, rep_dir, "aot", None, False, log)
            second = parse(err_r, unit)
            for i in again:
                r = results[case_of[i].key]
                o = outcome(second.get(i), rc_r, err_r)
                r["native_repeat"] = o["exec"]
                if o["exec"] is not None and not_run(o, engine="aot"):
                    r["class"] = "wrong-engine"
                elif o["exec"] != r["native"]["exec"]:
                    r["class"] = "native-nondeterministic"
        # Both engines finished but took different paths: the step count
        # can hide a wrong value, so compare the values themselves.
        diverged = [i for i in live
                    if results[case_of[i].key]["class"]
                    == "native-fails-elsewhere"
                    and (results[case_of[i].key]["interpreter"]["exec"]
                         or [0, 1])[1] == 0
                    and (results[case_of[i].key]["native"]["exec"]
                         or [0, 1])[1] == 0]
        if diverged and not args.no_runtime:
            value_divergence(gti, where, unit, diverged, case_of, results,
                             log)
        kib = [i for i in live
               if results[case_of[i].key]["class"] in KIB_CLASSES]
        if kib:
            verify_native_values(gti, where, unit, kib, case_of, results,
                                 log, args.no_runtime)
        if ok and not args.no_runtime:
            rt = where / "runtime"
            unit.write(rt, runtime=True, only=ok)
            rc_b, err_b = compile_unit(gti, rt, "interpreter", None, True,
                                       log)
            if rc_b == 0:
                p = subprocess.run([str(rt / "prog")], capture_output=True,
                                   text=True, timeout=60)
                vals = p.stdout.split()
                if len(vals) == 2 * len(ok):
                    for k, i in enumerate(ok):
                        r = results[case_of[i].key]
                        r["compile_value"], r["run_value"] = \
                            vals[k], vals[len(ok) + k]
                        if vals[k] != vals[len(ok) + k]:
                            r["class"] = "runtime-diff"
                    # Equal traces do not prove equal values: compare
                    # native's macro values with the program's too.
                    still = [i for i in ok if results[case_of[i].key]
                             ["class"] == "match"]
                    if still:
                        verify_native_values(
                            gti, where, unit, still, case_of, results, log,
                            False, demote_to="native-value-diff",
                            subdir="runtime-native")
                else:
                    for i in ok:
                        results[case_of[i].key]["runtime"] = \
                            f"run rc={p.returncode} printed {len(vals)}"
            else:
                for i in ok:
                    results[case_of[i].key]["runtime"] = \
                        "runtime build failed"
        # Budget boundaries for cases that matched at the full budget.
        if args.sweep:
            for i in live:
                r = results[case_of[i].key]
                if r["class"] != "match" or case_of[i].key not in swept:
                    continue
                ie = r["interpreter"]
                solo = where / f"sweep{i}"
                unit.write(solo, only=[i], bare=True)
                # The compile charges a little before the request, and how
                # much depends on the program, so measure it on the solo
                # program the sweep compiles: the batch's figure is wrong.
                rc0, e0 = compile_unit(gti, solo, "interpreter", None, False,
                                       log)
                base = parse(e0, unit).get(i) or {}
                budget = base.get("budget")
                steps = (base.get("exec") or (0,))[0]
                if budget is None or not steps:
                    r["sweep_error"] = "solo program made no request"
                    r["class"] = "sweep-diff"
                    continue
                offset = request_offset(gti, budget)
                # The boundary, and interior points where a charge or
                # position that drifts mid-run would show.
                standard = set() if args.tail_only else {
                    steps // 4, steps // 2, 3 * steps // 4,
                    steps - 1, steps, steps + 1}
                points = sorted((standard
                                 | set(range(max(1, steps - args.tail), steps))
                                 | tail_sample(case_of[i].key, steps, args))
                                - {0})
                diffs = []
                for k in points:
                    lim = offset + k
                    o = {}
                    for e in ("interpreter", "aot"):
                        rc1, e1 = compile_unit(gti, solo, e, lim, False, log)
                        o[e] = outcome(parse(e1, unit).get(i), rc1, e1)
                    why = [f"{e}: {w}" for e in o if (w := not_run(o[e], engine=e))]
                    for e in o:
                        count_limit_run("lifetimes", e, not not_run(o[e], engine=e))
                    if why:
                        r["sweep_error"] = f"point {k} not run: {'; '.join(why)}"
                        r["class"] = "sweep-diff"
                        break
                    granted = {o[e]["budget"] for e in o}
                    if granted != {k}:
                        r["sweep_error"] = (f"point {k} granted the request "
                                            f"{sorted(granted, key=str)}")
                        r["class"] = "sweep-diff"
                        break
                    if (o["interpreter"]["exec"], o["interpreter"]["diag"]) \
                            != (o["aot"]["exec"], o["aot"]["diag"]):
                        diffs.append({"steps": k, "interpreter":
                                      o["interpreter"], "native": o["aot"]})
                r["sweep_points"] = points
                if diffs and not r.get("sweep_error") and args.tail < 24:
                    # Give the full range in one go: every budget in the
                    # last 24 steps.
                    dense = [k for k in range(max(1, steps - 24), steps + 2)
                             if k not in points]
                    for k in dense:
                        o = {}
                        for e in ("interpreter", "aot"):
                            rc1, e1 = compile_unit(gti, solo, e, offset + k,
                                                   False, log)
                            o[e] = outcome(parse(e1, unit).get(i), rc1, e1)
                        why = [f"{e}: {w}" for e in o if (w := not_run(o[e], engine=e))]
                        for e in o:
                            count_limit_run("lifetimes", e, not not_run(o[e], engine=e))
                        if why:
                            r["sweep_error"] = f"point {k} not run: {'; '.join(why)}"
                            r["class"] = "sweep-diff"
                            break
                        if (o["interpreter"]["exec"], o["interpreter"]["diag"])\
                                != (o["aot"]["exec"], o["aot"]["diag"]):
                            diffs.append({"steps": k, "interpreter":
                                          o["interpreter"], "native": o["aot"]})
                    diffs.sort(key=lambda x: x["steps"])
                    r["sweep_dense"] = [max(1, steps - 24), steps + 1]
                if diffs:
                    r["sweep"] = diffs
                    r["class"] = "sweep-diff"
        print(f"batch {bi}: {len(live)} compiled, "
              f"{len(batch) - len(live)} skipped", flush=True)

    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        list(pool.map(lambda a: do_batch(*a), enumerate(batches)))

    # Both engines fail on an int* array where the interpreter stops at its
    # known pointer-array bug: known-interpreter-bug-pointer-array only if
    # the same case with int elements matches as a whole tuple.
    twin_of = {}
    for k, r in results.items():
        c = Case(*k.split("/"))
        ie = r["interpreter"]["exec"]
        if (r["class"] in ("native-fails-elsewhere", KIB_PTR_ARRAY)
                and ie and ie[1] == 2
                and c.value in ("pointer", "pointer_cmp")
                and c.shape in PTR_ARRAY_SHAPES
                and any(PROFILE_FAILURE in d
                        for d in r["interpreter"]["diag"])):
            twin_of[k] = Case(**{**asdict(c), "value": "i32"})
    if twin_of and not args.no_runtime:
        twins = sorted({t for t in twin_of.values() if t.key not in results},
                       key=lambda t: t.key)
        before = set(results)
        tb = [twins[k:k + args.batch] for k in range(0, len(twins), args.batch)]
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            list(pool.map(lambda a: do_batch(900 + a[0], a[1]),
                          enumerate(tb)))
        for k, t in twin_of.items():
            tr = results.get(t.key)
            ok = tr is not None and tr["class"] == "match" \
                and tr["interpreter"]["exec"] == tr["native"]["exec"]
            results[k]["twin"] = {"key": t.key,
                                  "class": tr["class"] if tr else "skipped",
                                  "exec": tr["interpreter"]["exec"]
                                  if tr else None}
            if ok and results[k]["class"] == "native-fails-elsewhere":
                results[k]["class"] = KIB_PTR_ARRAY
            elif not ok and results[k]["class"] == KIB_PTR_ARRAY:
                results[k]["class"] = "native-accepts"
                results[k]["kib_check"] = "i32 twin does not match"
        for k in set(results) - before:
            del results[k]
            skipped.pop(k, None)

    # Per-axis counts.
    table = {a: {v: collections.Counter() for v in vs}
             for a, vs in AXES.items()}
    for c in chosen:
        k = c.key
        cls = results[k]["class"] if k in results else "skipped"
        for a in AXIS_NAMES:
            table[a].setdefault(getattr(c, a), collections.Counter())[cls] += 1
    for k in na:
        c = Case(*k.split("/"))
        for a in AXIS_NAMES:
            table[a].setdefault(getattr(c, a), collections.Counter())[
                "n/a(universe)"] += 1
    classes = collections.Counter(r["class"] for r in results.values())
    classes["skipped"] = len(skipped)
    gaps = coverage_gaps(chosen, results) if not (
        args.cases or args.deepen or args.random or args.pairs
        or args.ordinary or args.btypes) \
        else []
    summary = {"gti": str(gti), "gti_sha256": file_sha256(gti),
               "chosen_keys": [c.key for c in chosen],
               "universe": len(universe),
               "applicable": len(applicable_cases), "chosen": len(chosen),
               "classes": dict(classes), "skipped": skipped,
               "host_unavailable": len(HOST_SEEN),
               "native_did_not_finish": len(HOST_AGAIN),
               "coverage_gaps": gaps,
               "refusal_groups": refusal_groups(results),
               "results": results,
               "per_axis": {a: {v: dict(cnt) for v, cnt in vs.items()}
                            for a, vs in table.items()}}
    (out / "summary.json").write_text(json.dumps(summary, indent=1))
    print("classes:", dict(classes))
    print(H.counts())
    if gaps:
        print("axis values with no completing interpreter case:", gaps)
    bad = {k: v for k, v in classes.items()
           if k not in ("match", "skipped", "both-unstaged",
                        BOTH_REFUSE_STAGING, "invalid-program")
           + KIB_CLASSES}
    return 1 if bad or gaps or HOST_SEEN else 0


CLASS_ORDER = ["match", "sweep-diff", "native-refuses",
               "native-refuses-interpreter-fails",
               "native-fails-elsewhere", "native-value-diff",
               "known-interpreter-bug",
               "known-interpreter-bug-heap-partial-move",
               "known-interpreter-bug-payload-reassign",
               "known-interpreter-bug-pointer-array",
               "native-nondeterministic",
               "native-accepts", "worker-terminated", "runtime-diff",
               "native-did-not-finish", "host-unavailable", "wrong-engine", "request-without-execution",
               "native-not-run",
               "interpreter-missing", "both-unstaged",
               "both-refuse-staging",
               "native-refuses-ordinary-accepts", "invalid-program",
               "skipped"]


def table(paths: list[Path]) -> str:
    """Markdown counts per class for each run, and per axis value over all
    of them, with skips and structural n/a per axis value."""
    runs = [(p, json.loads(p.read_text())) for p in paths]
    lines = ["| run | cases | " + " | ".join(CLASS_ORDER) +
             " | run-time checked |", "|---" * (len(CLASS_ORDER) + 3) + "|"]
    for p, d in runs:
        c = d["classes"]
        rt = sum("run_value" in r for r in d["results"].values())
        lines.append(f"| {p.parent.name} | {d['chosen']} | " +
                     " | ".join(str(c.get(k, 0)) for k in CLASS_ORDER) +
                     f" | {rt} |")
    per = collections.defaultdict(collections.Counter)
    for _, d in runs:
        for key, r in d["results"].items():
            for a, v in zip(AXIS_NAMES, key.split("/")):
                per[(a, v)][r["class"]] += 1
        for key in d["skipped"]:
            for a, v in zip(AXIS_NAMES, key.split("/")):
                per[(a, v)]["skipped"] += 1
    na = collections.Counter()
    for c in all_cases():
        if applicable(c):
            for a in AXIS_NAMES:
                na[(a, getattr(c, a))] += 1
    lines += ["", "| axis | value | " + " | ".join(CLASS_ORDER) +
              " | n/a in universe |", "|---" * (len(CLASS_ORDER) + 3) + "|"]
    for a, vs in AXES.items():
        for v in vs:
            c = per[(a, v)]
            lines.append(f"| {a} | {v} | " + " | ".join(
                str(c.get(k, 0)) for k in CLASS_ORDER) + f" | {na[(a, v)]} |")
    groups: dict[str, list[str]] = collections.defaultdict(list)
    for _, d in runs:
        for m, ks in refusal_groups(d["results"]).items():
            groups[m] += ks
    lines += ["", "| native refusal (numbers as N) | cases | example |",
              "|---|---|---|"]
    for m, ks in sorted(groups.items(), key=lambda kv: -len(kv[1])):
        lines.append(f"| {m} | {len(ks)} | {ks[0]} |")
    gaps = [g for _, d in runs for g in d.get("coverage_gaps", [])]
    if gaps:
        lines += ["", "Axis values with no completing interpreter case: "
                  + ", ".join(gaps)]
    return "\n".join(lines) + "\n"


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--gti", type=Path, required=False,
                   help="absolute path of the compiler to test")
    p.add_argument("--out", type=Path, help="output tree; one per run")
    p.add_argument("--jobs", type=int, default=6)
    p.add_argument("--batch", type=int, default=24)
    p.add_argument("--seed", type=int, default=20261216)
    p.add_argument("--limit", type=int, default=0)
    p.add_argument("--sweep", action="store_true")
    p.add_argument("--tail", type=int, default=0,
                   help="also sweep every budget in the last TAIL steps")
    p.add_argument("--tail-sample", type=int, default=3,
                   help="seeded budgets per case from the last window")
    p.add_argument("--tail-window", type=int, default=24)
    p.add_argument("--random", type=int, default=0,
                   help="run a seeded uniform sample of this many cases from "
                   "the whole product (use a new --seed each time)")
    p.add_argument("--include-known", action="store_true",
                   help="with --random, keep axis values that are known "
                   "native refusals (KNOWN_REFUSED)")
    p.add_argument("--sweep-count", type=int, default=0,
                   help="with --sweep, sweep only a seeded sample of this "
                   "many matching cases")
    p.add_argument("--tail-only", action="store_true",
                   help="with --sweep, use only the seeded tail points")
    p.add_argument("--ordinary", action="store_true",
                   help="run every ordinary-code case: plain, move and "
                   "compound assignment, reassignment in a loop, passing and "
                   "returning by value, at every place and value type")
    p.add_argument("--btypes", action="store_true",
                   help="run every phase 4 (b) value-type case: exact float "
                   "and double bits, payload enum variant changes, views and "
                   "pointers read after their owner changes, at every place, "
                   "direct and through a pointer")
    p.add_argument("--pairs", action="store_true",
                   help="run every two-object case (records with cleanup "
                   "fields relocated, taken or swapped between each other)")
    p.add_argument("--sample", type=int, default=0,
                   help="with --deepen, run a seeded sample of this size")
    p.add_argument("--deepen", type=Path, nargs="+", help="summary.json "
                   "files whose non-matching cases to explore one axis at a "
                   "time; cases already in them are not rerun")
    p.add_argument("--no-runtime", action="store_true")
    p.add_argument("--repeat", type=float, default=0.0,
                   help="run native a second time on every case of the "
                   "newest families and this fraction of the rest (the "
                   "sampled cases alone); a changed tuple is "
                   "native-nondeterministic")
    p.add_argument("--list", action="store_true",
                   help="print the chosen cases and exit")
    p.add_argument("--operation", nargs="+", default=[],
                   help="every applicable row of these families (Case "
                   "operation), e.g. nest clean")
    p.add_argument("--list-applicable", action="store_true",
                   help="print 'operation key' for every applicable row")
    p.add_argument("--list-chosen", action="store_true",
                   help="print the keys a run with these same options would "
                   "choose, one per line, and exit (the expected-row list "
                   "for check_rulings.py --final --expect)")
    p.add_argument("--table", type=Path, nargs="+",
                   help="print the count tables for these summary.json")
    p.add_argument("--subset", type=Path, help="a file of case keys")
    p.add_argument("--fraction", type=float, default=0.0,
                   help="run a seeded share (0-1) of the selection")
    p.add_argument("--copy-first", action="store_true",
                   help="rewrite f(*p) as a copy, then f(copy)")
    p.add_argument("cases", nargs="*", help="case keys to run instead of "
                   "the pairwise selection")
    args = p.parse_args()
    global PRODUCT_TEXTS
    PRODUCT_TEXTS = bool(args.gti) and NT.phase7(args.gti)
    global COPY_FIRST
    COPY_FIRST = args.copy_first
    if args.subset:
        args.cases += [l.strip() for l in args.subset.read_text().splitlines()
                       if l.strip() and not l.startswith("#")]
    if args.table:
        print(table(args.table), end="")
        return 0
    if args.list_chosen:
        for c in select(args)[2]:
            print(c.key)
        return 0
    if args.list_applicable:
        for c in select(args)[1]:
            print(c.operation, c.key)
        return 0
    if not args.list and (args.gti is None or not args.gti.is_absolute()):
        p.error("--gti must be given as an absolute path")
    if not args.list and args.out is None:
        p.error("--out is required")
    if args.list:
        universe = all_cases()
        app = []
        for c in universe:
            try:
                render(c, 0)
                app.append(c)
            except NotApplicable:
                pass
        for c in pairwise(app, args.seed):
            print(c.key)
        return 0
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
