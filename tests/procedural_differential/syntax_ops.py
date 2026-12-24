#!/usr/bin/env python3
"""Every std::syntax operation, once with ordinary input and once at each
of its edges, under the interpreter and twice under forced native.

syntax_diff.py composes the token builders; this covers the operations
one at a time: size, kind, text, adjacent, slice, group, location,
literal, string_literal, punctuation, identifier, keyword, fresh,
reference, join, parse, splice, fail, fail_related, read_string_literal,
string_value, source_span, and for a `source` macro interpolations,
raw_text, raw_span and lex. Edges: empty input, the first and last
token, indexes past the end and begin after end, a group that does not
open or is unbalanced, invalid spellings for each token class, parse of
invalid text, escapes, raw strings and non-ASCII text, splice of empty
and nested groups, repeated fresh names, fail spans from the caller, the
macro and a fresh token, a string read from a token that is not one, and
a large input (thousands of tokens).

Each case is its own program. A case matches only when the interpreter
and both native runs agree on every request's tuple, the program output,
and every diagnostic line (message, location, notes). Hygiene: the
library and main both declare k_; identifier("k_") names the caller's,
reference(fresh("k_")) must name neither.

Step limits: every case is rerun at its total minus one, the total and
plus one; the ordinary case of each operation (`sweep` in its name list)
also gets a charge sweep: the interpreter at every budget (the first and
last --window steps of a longer run) and both engines one step on each
side of every point where a charge is larger than one.

    syntax_ops.py --gti GTI --out DIR [--jobs N] [--only NAME...]
"""
from __future__ import annotations
import argparse, concurrent.futures, json, os, re, subprocess
from pathlib import Path

import lifetimes as L
import criterion as K

EXEC = re.compile(r"macro-execution engine=(\w+) steps=(\d+) failure=(\d+) "
                  r"function=(\d+) block=(\d+) instruction=(\d+)")
BUDGET = re.compile(r"macro-request request=\d+ .*? steps=(\d+)")

HEAD = """export module library;
import std.syntax;
import std.string;
import std.string_view;
import std.vector;
// identifier("k_") names the caller's k_; reference(fresh("k_")) names
// neither this nor the caller's.
export constexpr int k_ = 1000;
constexpr std::string dg(uint64_t v) {
  if (v == 0u64) { return std::string("0"); }
  mut std::string r{};
  mut uint64_t n = v;
  while (n > 0u64) { r.push_back(char(uint8_t(48u64 + n % 10u64))); n = n / 10u64; }
  mut std::string s{};
  mut uint64_t i = r.size();
  while (i > 0u64) { i = i - 1u64; s.push_back(r[i]); }
  return s;
}
constexpr std::syntax::tokens P(std::string_view s, std::syntax::span at) {
  return std::syntax::punctuation(s, at); }
constexpr std::syntax::tokens J(std::syntax::tokens a, std::syntax::tokens b) {
  return std::syntax::join(a, b); }
constexpr std::syntax::expr num(uint64_t v, std::syntax::span at) {
  return std::syntax::parse(std::syntax::literal(dg(v).view(), at)); }
"""

ARGS = "40 + 2"
LARGE = " + ".join(["1"] * 1500)           # 2,999 tokens inside the braces
# A 1,500-term chain cannot be parsed as one expression: the compiler
# itself crashes on a `1 + 1 + ...` chain of about 600 terms (an ordinary
# compile does too), so large inputs are walked and sliced, and the deep
# parse uses 300 terms.
DEEP = " + ".join(["1"] * 300)
S = "std::syntax::"
AT = f"auto at = {S}location(input, 0u64, 1u64);"
N = f"uint64_t n = {S}size(input);"

# name -> (macro input kind, body lines, args)
CASES: dict[str, tuple[str, list[str], str]] = {}
SWEEP: set[str] = set()


def case(name, body, args=ARGS, kind="tokens", sweep=False):
    CASES[name] = (kind, [N, AT] + body if kind == "tokens" else body, args)
    if sweep:
        SWEEP.add(name)


# size
case("size", ["return num(n, at);"], sweep=True)
case("size_braces_only", ["return num(n, at);"], args="")
case("size_empty_slice", [f"return num({S}size({S}slice(input, 1u64, 1u64)), at);"], args="")
case("size_large", ["return num(n, at);"], args=LARGE)
# kind
case("kind_all", ["mut uint64_t r = 0u64;",
                  f"for (mut uint64_t i = 0u64; i < n; i++) {{ r = r * 3u64 + {S}kind(input, i).size(); }}",
                  "return num(r % 1000000u64, at);"], sweep=True)
case("kind_first_last", [f"return num({S}kind(input, 0u64).size() * 100u64 + {S}kind(input, n - 1u64).size(), at);"])
case("kind_classes", ["mut uint64_t r = 0u64;",
                      f"for (mut uint64_t i = 0u64; i < n; i++) {{ r = r * 7u64 + {S}kind(input, i).size(); }}",
                      "return num(r % 1000000007u64, at);"],
     args='k_ + 1.5 * "s" + \'c\' + true + R"x(raw)x" + return')
case("kind_past", [f"return num({S}kind(input, n).size(), at);"])
case("kind_large", ["mut uint64_t r = 0u64;",
                    f"for (mut uint64_t i = 0u64; i < n; i++) {{ r = r + {S}kind(input, i).size(); }}",
                    "return num(r, at);"], args=LARGE)
# text
case("text_whole", [f"return num({S}text(input).size(), at);"], sweep=True)
case("text_inner", [f"return num({S}text({S}slice(input, 1u64, n - 1u64)).size(), at);"])
case("text_empty", [f"return num({S}text({S}slice(input, 1u64, 1u64)).size(), at);"], args="")
case("text_nonascii", [f"return num({S}text(input).size(), at);"], args='"Café ☕" + "\\u00e9"')
case("text_large", [f"return num({S}text(input).size(), at);"], args=LARGE)
# adjacent
for nm, a in (("adjacent_spaced", "40 + 2"), ("adjacent_tight", "40+2")):
    case(nm, ["mut uint64_t r = 0u64;",
              f"for (mut uint64_t i = 0u64; i + 1u64 < n; i++) {{ r = r * 2u64; if ({S}adjacent(input, i)) {{ r = r + 1u64; }} }}",
              "return num(r, at);"], args=a, sweep=nm == "adjacent_tight")
case("adjacent_last", [f"return num({S}adjacent(input, n - 1u64) ? 1u64 : 2u64, at);"])
case("adjacent_past", [f"return num({S}adjacent(input, n) ? 1u64 : 2u64, at);"])
# slice
case("slice_inner", [f"return {S}parse({S}slice(input, 1u64, n - 1u64));"], sweep=True)
case("slice_whole", [f"return num({S}size({S}slice(input, 0u64, n)), at);"])
case("slice_empty", [f"return num({S}size({S}slice(input, 2u64, 2u64)), at);"])
case("slice_end_past", [f"return num({S}size({S}slice(input, 1u64, n + 1u64)), at);"])
case("slice_begin_past", [f"return num({S}size({S}slice(input, n + 1u64, n + 1u64)), at);"])
case("slice_reversed", [f"return num({S}size({S}slice(input, 3u64, 1u64)), at);"])
case("slice_of_slice", [f"auto s = {S}slice(input, 1u64, n - 1u64);",
                        f"return {S}parse({S}slice(s, 0u64, {S}size(s)));"])
case("slice_large", [f"return {S}parse({S}slice(input, n - 4u64, n - 1u64));"], args=LARGE)
case("parse_deep", [f"return {S}parse({S}slice(input, 1u64, n - 1u64));"], args=DEEP)
case("join_rebuild_large", [f"mut auto t = {S}slice(input, 1u64, 2u64);",
                            f"for (mut uint64_t i = 2u64; i + 1u64 < n; i++) {{ t = J(t, {S}slice(input, i, i + 1u64)); }}",
                            f"return num({S}size(t), at);"], args=LARGE)
# group
case("group_outer", [f"return num({S}size({S}group(input, 0u64)), at);"], sweep=True)
case("group_nested", [f"auto g = {S}group(input, 1u64);",
                      f"return {S}parse(g);"], args="(1 + (2 * 3)) * 4")
case("group_inner_slice", [f"auto g = {S}group(input, 4u64);",
                           f"return {S}parse({S}slice(g, 1u64, {S}size(g) - 1u64));"],
     args="(1 + (2 * 3)) * 4")
case("group_not_opening", [f"return num({S}size({S}group(input, 2u64)), at);"])
case("group_closing", [f"return num({S}size({S}group(input, n - 1u64)), at);"])
case("group_past", [f"return num({S}size({S}group(input, n)), at);"])
case("group_of_slice_unbalanced", [f"auto s = {S}slice(input, 0u64, 3u64);",
                                   f"return num({S}size({S}group(s, 1u64)), at);"],
     args="(1 + 2) * 3")
# location
case("location_inner", [f"return {S}parse({S}literal(\"7\", {S}location(input, 1u64, n - 1u64)));"], sweep=True)
case("location_empty", [f"return {S}parse({S}literal(\"7\", {S}location(input, 1u64, 1u64)));"])
case("location_past", [f"return {S}parse({S}literal(\"7\", {S}location(input, 0u64, n + 1u64)));"])
case("location_reversed", [f"return {S}parse({S}literal(\"7\", {S}location(input, 3u64, 1u64)));"])
case("location_empty_input", [f"return {S}parse({S}literal(\"7\", {S}location({S}slice(input, 1u64, 1u64), 0u64, 1u64)));"], args="")
# literal
for nm, sp in (("literal_int", "42"), ("literal_u64", "42u64"), ("literal_float", "1.5"),
               ("literal_char", "'c'"), ("literal_bad", "4x2"), ("literal_empty", ""),
               ("literal_two", "1 2"), ("literal_neg", "-1"), ("literal_huge", "99999999999999999999999")):
    case(nm, [f"return {S}parse({S}literal(\"{sp.replace(chr(39), chr(39))}\", at));"],
         sweep=nm == "literal_int")
# string_literal
for nm, v in (("sl_plain", "abc"), ("sl_escapes", 'a\\"b\\\\n\\t'), ("sl_nonascii", "Café ☕"),
              ("sl_empty", ""), ("sl_braces", "{}{{"), ("sl_newline", "a\\nb")):
    case(nm, [f"return {S}parse({S}string_literal(\"{v}\", at));"], sweep=nm == "sl_plain")
# punctuation
case("punct_plus", [f"return {S}parse(J({S}literal(\"1\", at), J(P(\"+\", at), {S}literal(\"2\", at))));"], sweep=True)
case("punct_shift", [f"return {S}parse(J({S}literal(\"1\", at), J(P(\"<<\", at), {S}literal(\"3\", at))));"])
case("punct_bad", [f"return {S}parse(J({S}literal(\"1\", at), J(P(\"@\", at), {S}literal(\"2\", at))));"])
case("punct_empty", [f"return {S}parse(J({S}literal(\"1\", at), J(P(\"\", at), {S}literal(\"2\", at))));"])
case("punct_two", [f"return {S}parse(J({S}literal(\"1\", at), J(P(\"+ -\", at), {S}literal(\"2\", at))));"])
case("punct_ident", [f"return {S}parse(J({S}literal(\"1\", at), J(P(\"k_\", at), {S}literal(\"2\", at))));"])
# identifier
case("ident_caller", [f"return {S}parse({S}identifier(\"k_\", at));"], sweep=True)
case("ident_bad", [f"return {S}parse({S}identifier(\"1x\", at));"])
case("ident_keyword", [f"return {S}parse({S}identifier(\"return\", at));"])
case("ident_nonascii", [f"return {S}parse({S}identifier(\"café\", at));"])
case("ident_empty", [f"return {S}parse({S}identifier(\"\", at));"])
case("ident_unknown", [f"return {S}parse({S}identifier(\"nowhere_\", at));"])
# keyword
case("kw_true", [f"return {S}parse(J(P(\"(\", at), J({S}keyword(\"true\", at), J(P(\"?\", at), J({S}literal(\"1\", at), J(P(\":\", at), J({S}literal(\"2\", at), P(\")\", at))))))));"], sweep=True)
case("kw_bad", [f"return {S}parse({S}keyword(\"notakeyword\", at));"])
case("kw_ident", [f"return {S}parse({S}keyword(\"k_\", at));"])
case("kw_return", [f"return {S}parse({S}keyword(\"return\", at));"])
# fresh and reference
case("fresh_unbound", [f"return {S}parse({S}reference({S}fresh(\"k_\", at)));"])
LAMBDA = ("J(P(\"[\", at), J({a}, J(P(\"=\", at), J({S}literal(\"5\", at), J(P(\"]\", at), "
          "J(P(\"(\", at), J(P(\")\", at), J(P(\"{{\", at), J({S}keyword(\"return\", at), "
          "J({b}, J(P(\"+\", at), J({S}identifier(\"k_\", at), J(P(\";\", at), "
          "J(P(\"}}\", at), J(P(\"(\", at), P(\")\", at))))))))))))))))")
case("fresh_hygiene", [f"auto f = {S}fresh(\"k_\", at);",
                       f"return {S}parse({LAMBDA.format(a=S + 'reference(f)', b=S + 'reference(f)', S=S)});"],
     sweep=True)
def fold(parts: list[str]) -> str:
    """J(a, J(b, ... z)) over token expressions."""
    out = parts[-1]
    for p in reversed(parts[:-1]):
        out = f"J({p}, {out})"
    return out


def toks(spec: str) -> list[str]:
    """Space-separated: @name is reference(name), #n a literal, a word in
    KW a keyword, other words punctuation."""
    out = []
    for w in spec.split():
        if w.startswith("@"):
            out.append(f"{S}reference({w[1:]})")
        elif w.startswith("#"):
            out.append(f"{S}literal(\"{w[1:]}\", at)")
        elif w in ("return",):
            out.append(f"{S}keyword(\"{w}\", at)")
        elif w == "K":
            out.append(f"{S}identifier(\"k_\", at)")
        else:
            out.append(f"P(\"{w}\", at)")
    return out


case("fresh_repeat", [f"auto a = {S}fresh(\"k_\", at);", f"auto b = {S}fresh(\"k_\", at);",
                      f"auto c = {S}fresh(\"k_\", at);",
                      f"return {S}parse("
                      + fold(toks("[ @a = #1 , @b = #2 , @c = #3 ] ( ) { return "
                                  "@a * #100 + @b * #10 + @c + K ; } ( )")) + ");"])
case("fresh_two_names_same_binding", [f"auto f = {S}fresh(\"x\", at);", f"auto g = {S}fresh(\"x\", at);",
                                      f"return {S}parse({LAMBDA.format(a=S + 'reference(f)', b=S + 'reference(g)', S=S)});"])
case("fresh_many", ["mut uint64_t i = 0u64;", f"while (i < 200u64) {{ auto f = {S}fresh(\"k_\", at); i++; }}",
                    "return num(i, at);"])
# join
case("join_many", [f"mut auto t = {S}literal(\"0\", at);",
                   f"for (mut int i = 0; i < 300; i++) {{ t = J(t, J(P(\"+\", at), {S}literal(\"1\", at))); }}",
                   f"return {S}parse(t);"], sweep=True)
case("join_empty_left", [f"return {S}parse(J({S}slice(input, 1u64, 1u64), {S}literal(\"3\", at)));"])
case("join_input", [f"return {S}parse(J({S}slice(input, 1u64, n - 1u64), J(P(\"*\", at), {S}literal(\"2\", at))));"])
# parse of invalid text, by class
case("parse_punct", [f"return {S}parse(P(\"+\", at));"])
case("parse_keyword", [f"return {S}parse({S}keyword(\"return\", at));"])
case("parse_incomplete", [f"return {S}parse(J({S}literal(\"1\", at), P(\"+\", at)));"])
case("parse_empty", [f"return {S}parse({S}slice(input, 1u64, 1u64));"])
case("parse_trailing", [f"return {S}parse(J({S}literal(\"1\", at), {S}literal(\"2\", at)));"])
case("parse_statement", [f"return {S}parse(J({S}keyword(\"return\", at), J({S}literal(\"1\", at), P(\";\", at))));"])
case("parse_type_error", [f"return {S}parse(J({S}literal(\"1\", at), J(P(\"*\", at), {S}string_literal(\"x\", at))));"])
case("parse_unbalanced", [f"return {S}parse(J(P(\"(\", at), {S}literal(\"1\", at)));"])
# splice
case("splice_inner", [f"auto e = {S}parse({S}slice(input, 1u64, n - 1u64));",
                      f"return {S}parse(J({S}splice(e), J(P(\"*\", at), {S}literal(\"2\", at))));"], sweep=True)
case("splice_nested", [f"auto e = {S}parse({S}slice(input, 1u64, n - 1u64));",
                       f"auto e2 = {S}parse(J(P(\"(\", at), J({S}splice(e), P(\")\", at))));",
                       f"return {S}parse(J({S}splice(e2), J(P(\"-\", at), {S}splice(e))));"],
     args="((1 + 2) * 3)")
case("splice_empty", [f"auto e = {S}parse({S}slice(input, 1u64, 1u64));",
                      f"return {S}parse({S}splice(e));"], args="")
case("splice_twice", [f"auto e = {S}parse({S}slice(input, 1u64, n - 1u64));",
                      f"return {S}parse(J({S}splice(e), J(P(\"+\", at), {S}splice(e))));"])
# fail and fail_related, spans from the caller, the macro and a fresh token
CALLER = f"{S}location(input, 1u64, 2u64)"
MACRO = f"{S}location({S}literal(\"1\", at), 0u64, 1u64)"
FRESH = f"{S}location({S}reference({S}fresh(\"x\", at)), 0u64, 1u64)"
for nm, sp in (("caller", CALLER), ("macro", MACRO), ("fresh", FRESH)):
    case(f"fail_{nm}", [f"return {S}fail({sp}, \"Unsupported variant 'x'\");"], sweep=nm == "caller")
    for rn, rs in (("caller", CALLER), ("macro", MACRO), ("fresh", FRESH)):
        case(f"fail_related_{nm}_{rn}", [f"return {S}fail_related({sp}, \"Conflicting utility\", {rs});"],
             sweep=(nm, rn) == ("caller", "macro"))
case("fail_empty_message", [f"return {S}fail({CALLER}, \"\");"])
case("fail_nonascii_message", [f"return {S}fail({CALLER}, \"Café ☕ {{}} \\\"q\\\"\");"])
case("fail_whole_input", [f"return {S}fail({S}location(input, 0u64, n), \"whole\");"])
case("fail_large", [f"return {S}fail({S}location(input, 1u64, n - 1u64), \"large\");"], args=LARGE)
# read_string_literal, string_value, source_span
STR = '"a\\"b\\n☕ é"'
case("rsl_value", [f"auto d = {S}read_string_literal(input, 1u64);",
                   f"return num({S}string_value(d).size(), at);"], args=STR, sweep=True)
case("rsl_raw", [f"auto d = {S}read_string_literal(input, 1u64);",
                 f"return num({S}string_value(d).size(), at);"], args='R"x(raw "q" \\n)x"')
case("rsl_empty", [f"auto d = {S}read_string_literal(input, 1u64);",
                   f"return num({S}string_value(d).size(), at);"], args='""')
case("rsl_not_string", [f"auto d = {S}read_string_literal(input, 1u64);",
                        f"return num({S}string_value(d).size(), at);"])
case("rsl_past", [f"auto d = {S}read_string_literal(input, n);",
                  f"return num({S}string_value(d).size(), at);"], args=STR)
case("rsl_into_literal", [f"auto d = {S}read_string_literal(input, 1u64);",
                          f"return {S}parse({S}string_literal({S}string_value(d), at));"], args=STR)
case("source_span_fail", [f"auto d = {S}read_string_literal(input, 1u64);",
                          f"return {S}fail({S}source_span(d, 2u64, 3u64), \"inside\");"], args=STR)
case("source_span_nonascii", [f"auto d = {S}read_string_literal(input, 1u64);",
                              f"return {S}fail({S}source_span(d, 5u64, 8u64), \"scalar\");"], args=STR)
case("source_span_split_scalar", [f"auto d = {S}read_string_literal(input, 1u64);",
                                  f"return {S}fail({S}source_span(d, 5u64, 6u64), \"split\");"], args=STR)
case("source_span_past", [f"auto d = {S}read_string_literal(input, 1u64);",
                          f"return {S}fail({S}source_span(d, 0u64, 99u64), \"past\");"], args=STR)
case("source_span_reversed", [f"auto d = {S}read_string_literal(input, 1u64);",
                              f"return {S}fail({S}source_span(d, 3u64, 1u64), \"rev\");"], args=STR)
# source macros
G = f"auto g = {S}interpolations(input);"
case("interp_one", [G, f"return {S}parse({S}slice(g, 1u64, {S}size(g) - 1u64));"],
     args="a b {40 + 2} c", kind="source", sweep=True)
case("interp_none", [G, f"return {S}parse({S}literal({S}size(g) == 0u64 ? \"1\" : \"2\", {S}raw_span(input, 0u64, 1u64)));"],
     args="plain text only", kind="source")
case("interp_two", [G, f"return {S}parse(J({S}slice(g, 1u64, 4u64), J(P(\"+\", {S}raw_span(input, 0u64, 1u64)), {S}slice(g, 6u64, 9u64))));"],
     args="x {1 + 2} y {3 + 4} z", kind="source")
case("interp_string_brace", [G, f"return {S}parse({S}slice(g, 1u64, {S}size(g) - 1u64));"],
     args='text "}" {"q}"} more', kind="source")
case("interp_nonascii", [G, f"return {S}parse({S}slice(g, 1u64, {S}size(g) - 1u64));"],
     args="Café ☕ {40 + 2}", kind="source")
case("raw_text", [f"return {S}parse({S}literal(dg({S}raw_text(input).size()).view(), {S}raw_span(input, 0u64, 1u64)));"],
     args="a {b} Café ☕ c", kind="source", sweep=True)
case("raw_span_fail", [f"return {S}fail({S}raw_span(input, 2u64, 5u64), \"raw\");"], args="ab cdef gh", kind="source")
case("raw_span_past", [f"return {S}fail({S}raw_span(input, 0u64, 9999u64), \"raw\");"], args="ab cdef gh", kind="source")
case("raw_span_split_scalar", [f"return {S}fail({S}raw_span(input, 1u64, 2u64), \"raw\");"], args="é ☕", kind="source")
case("lex_ok", [f"return {S}parse({S}lex(input, 4u64, 10u64));"], args="xyz 40 + 2 w", kind="source", sweep=True)
case("lex_unbalanced", [f"auto t = {S}lex(input, 0u64, 4u64);",
                        f"return {S}parse(t);"], args="(40 + 2) w", kind="source")
case("lex_bad_token", [f"return {S}parse({S}lex(input, 0u64, 3u64));"], args="#@$ 40", kind="source")
case("lex_past", [f"return {S}parse({S}lex(input, 0u64, 9999u64));"], args="40 + 2", kind="source")
case("lex_reversed", [f"return {S}parse({S}lex(input, 4u64, 1u64));"], args="40 + 2", kind="source")
case("lex_empty", [f"return {S}parse({S}lex(input, 2u64, 2u64));"], args="40 + 2", kind="source")
case("lex_large", [f"auto m = {S}raw_text(input).size();",
                   f"return {S}parse({S}lex(input, m - 9u64, m));"], args=LARGE, kind="source")
case("lex_deep", [f"return {S}parse({S}lex(input, 0u64, {S}raw_text(input).size()));"], args=DEEP, kind="source")


def write(d: Path, name: str, steps_note: str = "") -> None:
    kind, body, args = CASES[name]
    d.mkdir(parents=True, exist_ok=True)
    t = f"{S}{kind}"
    lib = (HEAD + f"constexpr {S}expr b_(\n    {t} input) {{\n  "
           + "\n  ".join(body) + "\n}\n"
           + f"export #macro(proc) {S}expr m_({t} input) {{ return b_(input); }}\n")
    (d / "library.gti").write_text(lib)
    (d / "main.gti").write_text(
        'import "library.gti";\nimport std.io;\nint main() {\n  int k_ = 7;\n'
        f"  std::println(m_!({{{args}}}));\n  return k_ - 7;\n}}\n")


def build(gti: Path, d: Path, engine: str, steps: int | None = None,
          run: bool = True):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine,
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1")
    env.pop("GTI_TRACE_MACRO_INVENTORY", None)
    exe = f"prog-{engine}"
    cmd = [str(gti), "--progress=never", "--color=never", "main.gti"]
    cmd += ["-o", exe] if run else ["--emit-mir", "-o", "/dev/null"]
    if steps is not None:
        if steps < 1:
            raise ValueError(f"--constexpr-steps {steps} is not a limit")
        cmd += ["--constexpr-steps", str(steps)]
    p, again = L.H.run(cmd, cwd=d, env=env, timeout=900,
                       label=f"{d} {engine} steps={steps}")
    tr = [tuple(int(x) for x in m.groups()[1:]) for m in EXEC.finditer(p.stderr)]
    hu = L.HOST_UNAVAILABLE.findall(p.stderr)
    budget = [int(x) for x in BUDGET.findall(p.stderr)]
    diag = [re.sub(r"^.*/(main|library)\.gti", r"\1.gti", l)
            for l in p.stderr.splitlines()
            if not l.startswith("macro-") and l.strip()
            and not l.startswith("Diagnostics:")]
    out = None
    if run and p.returncode == 0:
        q = subprocess.run([str(d / exe)], capture_output=True, text=True,
                           timeout=60)
        out = q.stdout.splitlines()
    return {"trace": tr, "budget": budget, "diag": diag, "out": out,
            "rc": p.returncode, "engine": engine,
            # Which engine wrote the records (verifier V33).
            "engines": sorted(set(re.findall(r"^macro-(?:request|execution) .*?\bengine=(\w+)",
                                             p.stderr, re.M))),
            "runs": len(re.findall(r"^macro-run ", p.stderr, re.M)),
            "missing_workers": L.missing_workers(p.stderr),
            # A's 864d3ad0e: requests the native host could not run.
            "host_unavailable": len(hu),
            # Verifier V44: host-unavailable again when rerun alone.
            "host_again": bool(again),
            "requests": len(re.findall(r"^macro-request ", p.stderr, re.M))}


def ran(x) -> bool:
    """A traced run of the engine asked for (verifier V33, V37)."""
    return (x["rc"] != L.USAGE_EXIT and not x.get("host_unavailable")
            and bool(x.get("trace"))
            and x.get("requests", len(x["trace"])) == len(x["trace"])
            and x.get("engines") == [x["engine"]]
            and not (x["engine"] != "interpreter" and x.get("runs"))
            and not (x["engine"] == "aot" and x.get("missing_workers", 1)))


def compare(r):
    i, a, a2 = r
    # A usage error ran nothing (verifier V33): never a match.
    if any(x["rc"] == L.USAGE_EXIT for x in r):
        return "not-run"
    # A request the native host could not run (A's 864d3ad0e) ran nothing.
    if any(x.get("host_again") for x in r):
        return "native-did-not-finish"
    if any(x.get("host_unavailable") for x in r):
        return "host-unavailable"
    # Verifier V40: every request needs its execution record; a request
    # with none is never equal to another.
    if any(x.get("requests", len(x.get("trace") or [])) != len(x.get("trace") or []) for x in r):
        return "not-run"
    # A record from another engine, or naming none (verifier V33).
    if any(x.get("trace") and "engine" in x and (
            x["engines"] != [x["engine"]] or (x["engine"] != "interpreter" and x["runs"])
            or (x["engine"] == "aot" and x.get("missing_workers", 1)))
           for x in r):
        return "wrong-engine"
    # An error in the library itself (the macro's own code) makes the
    # program invalid; errors in main.gti come from the expansion and are
    # what some cases test.
    if any(l.startswith("library.gti") and "error[" in l for l in i["diag"]):
        return "invalid-program"
    # No macro request at all (the compiler ran nothing): never a match,
    # even when both engines fail alike (dead-compiler test).
    if not i["trace"]:
        return "no-request"
    if (a["trace"], a["diag"], a["out"]) != (a2["trace"], a2["diag"], a2["out"]):
        return "native-nondeterministic"
    if CRITERION:
        # PROFILE=native (owner decision 2026-12-20): failure kinds, not
        # steps; a limit's stop position is not compared.
        e = K.engines(i["trace"], a["trace"])
        if e == "improvement":
            # G4 (verifier V58): no ordinary program to check native's
            # value against: unchecked, and it blocks.
            return "improvement-unchecked"
        if e != "equal":
            return f"native-{e}"
        di, da = i["diag"], a["diag"]
        if K.limited(i["trace"]):
            di, da = K.without_stop(di), K.without_stop(da)
        if di != da:
            return "native-diagnostic-diff"
        if i["out"] != a["out"]:
            return "native-output-diff"
        return "match"
    if i["trace"] != a["trace"]:
        return "native-trace-diff"
    if i["diag"] != a["diag"]:
        return "native-diagnostic-diff"
    if i["out"] != a["out"]:
        return "native-output-diff"
    return "match"


INNER = 3
CRITERION = False


MID = 0


def one(gti: Path, out: Path, name: str, window: int) -> dict:
    d = out / name
    write(d, name)
    # The full builds write executables, so they run one at a time; the
    # step-limit builds write nothing and run INNER at a time.
    full = [build(gti, d, e) for e in ("interpreter", "aot", "aot")]
    pool = concurrent.futures.ThreadPoolExecutor(INNER)
    res = {"class": compare(full), "interpreter": full[0], "native": full[1]}
    tr = full[0]["trace"]
    if not tr or not full[0]["budget"] or CRITERION:
        # --criterion: the full-budget run only (budget limits are the
        # native gate's limits part).
        return res
    steps, budget = tr[0][0], full[0]["budget"][0]
    offset = L.request_offset(gti, budget)
    pts = {steps - 1, steps, steps + 1} - {0}
    if name in SWEEP:
        ks = range(1, steps + 2)
        mid: set[int] = set()
        if window and steps + 1 > 2 * window:
            ks = [k for k in ks if k <= window or k > steps + 1 - window]
            # Middle windows: show the middle only repeats the ends' charge
            # sites, or sweep the sites it adds.
            half = max(window // 2, 1)
            for j in range(1, MID + 1):
                c = window + j * (steps + 1 - 2 * window) // (MID + 1)
                mid |= set(range(max(c - half // 2, window + 1),
                                 min(c + half // 2, steps + 1 - window)))
            ks = sorted(set(ks) | mid)
        seen = {k: tuple(t[0][2:]) for k, t in zip(ks, pool.map(
                    lambda k: build(gti, d, "interpreter", offset + k, False)["trace"], ks))
                if t and t[0][0] != k}
        inside = sorted(seen)
        if mid:
            ends = {v for k, v in seen.items() if k not in mid}
            res["middle_points"] = len(mid)
            res["middle_only_sites"] = sorted(
                {v for k, v in seen.items() if k in mid} - ends)
        pts |= {j for k in inside for j in (k - 1, k, k + 1)
                if 1 <= j <= steps + 1}
        res["charge_points"] = len(inside)
    diffs = []
    ks = sorted(pts)
    runs = list(pool.map(lambda ke: build(gti, d, ke[1], offset + ke[0], False),
                         [(k, e) for k in ks for e in ("interpreter", "aot", "aot")]))
    pool.shutdown()
    for j, k in enumerate(ks):
        r = runs[3 * j:3 * j + 3]
        c = compare(r)
        for x in r:
            L.count_limit_run("syntax_ops", x["engine"], ran(x))
        if c != "match":
            diffs.append({"k": k, "class": c, "interpreter": r[0]["trace"],
                          "native": r[1]["trace"],
                          "diag": [r[0]["diag"][:2], r[1]["diag"][:2]]})
    res["limit_points"] = len(pts)
    res["limit_diffs"] = diffs
    if diffs and res["class"] == "match":
        res["class"] = "step-limit-diff"
    return res


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--gti", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--window", type=int, default=300)
    ap.add_argument("--only", nargs="*")
    ap.add_argument("--mid-windows", type=int, default=0,
                    help="with a windowed sweep, also sweep M middle windows of "
                         "window/2 steps and list charge sites found only there")
    ap.add_argument("--criterion", action="store_true",
                    help="PROFILE=native: full budget only, compared by criterion.py")
    ap.add_argument("--inner", type=int, default=3,
                    help="builds run at once inside one case")
    a = ap.parse_args()
    gti = a.gti.resolve()
    global INNER, MID, CRITERION
    INNER, MID, CRITERION = a.inner, a.mid_windows, a.criterion
    names = [n for n in CASES if not a.only or n in a.only]
    results = {}
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for n, r in zip(names, pool.map(lambda n: one(gti, a.out, n, a.window), names)):
            results[n] = r
            i = r["interpreter"]
            print(f"{r['class']:24} {n:32} {i['trace'][:1]} out={i['out']} "
                  f"{(i['diag'] or [''])[0][:110]}", flush=True)
            if "middle_points" in r:
                print(f"    middle: {r['middle_points']} points; sites only in the "
                      f"middle: {r['middle_only_sites'] or 'none'}", flush=True)
    classes: dict[str, int] = {}
    for r in results.values():
        classes[r["class"]] = classes.get(r["class"], 0) + 1
    (a.out / "summary.json").write_text(json.dumps(
        {"classes": classes, "results": results,
         "host_unavailable": len(L.HOST_SEEN),
         "native_did_not_finish": len(L.HOST_AGAIN)}, indent=1))
    print("classes:", classes)
    print(L.H.counts())
    ok = {"match", "improvement"} if CRITERION else {"match"}
    return 0 if set(classes) <= ok and classes and not L.HOST_SEEN else 1


if __name__ == "__main__":
    raise SystemExit(main())
