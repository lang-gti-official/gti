"""Shapes of real reports for the borrow-verdict comparison with Rust.

`rust_borrow_model.py` crosses a few routes completely. This module adds the shapes
that past reports used, in groups. A shape has variants, each a route of the model,
and the comparison takes enough cases to see every pair of choices from two axes.

In the templates, `$` stands for what the axes choose, in the language of the text:

    $P $Q $E $x     the borrowed leaf's type with lifetime a, with b, elided, with 'x
    $X $Y $Z        the same (a, b, elided) for a `mut` reference to the owner
    $H(a) $M(x;a)   the holder's type, and a holder made from the leaf `x`
    $T(x)           the borrowed leaf of a `mut` reference to the owner
    $R(x) $D(x)     an int read from a leaf, or through a `mut` reference
    $S(x)           a write through a `mut` reference that keeps the value
    $O $V $W        a borrow of the owner, of a second one, and a `mut` borrow
    $L $l           a local owner of the leaf's kind, and a borrow of it

`GROUPS` says how each GTI construct is written in Rust. A shape marked `approximate`
has a Rust program of another structure: agreement there is not evidence that GTI is
right.
"""

from __future__ import annotations

from dataclasses import dataclass, replace
from itertools import combinations, product
import re
import zlib

from debug.rust_borrow_model import INT, TEXT, Context, Pair, Route


def _expand(text: str, c: Context, rust: int) -> str:
    leaf, owner = c.leaf, c.owner
    simple = {"P": leaf.param, "Q": leaf.other, "E": leaf.elided, "X": owner.mut_type("a"),
              "Y": owner.mut_type("b"), "Z": owner.mut_type("e"), "O": c.borrow(),
              "V": c.borrow("p"), "W": owner.mut_borrow, "L": leaf.local, "l": leaf.borrow_local,
              "x": Pair("", leaf.param.rust.replace("'a", "'x"))}
    text = re.sub(r"\$M\((.*?);(\w)\)",
                  lambda m: c.make(_expand(m[1], c, rust), m[2])[rust], text)
    text = re.sub(r"\$T\((.*?)\)", lambda m: leaf.shared[rust].replace("{}", m[1]), text)
    text = re.sub(r"\$H\((\w+)\)",
                  lambda m: (c.elided_type() if m[1] == "e" else c.type(m[1]))[rust], text)
    for name, form in (("R", leaf.read), ("D", owner.mut_read), ("S", owner.mut_write)):
        text = re.sub(r"\$%s\((.*?)\)" % name,
                      lambda m, form=form: form[rust].replace("{{", "{").replace("}}", "}")
                      .replace("{}", m[1]), text)
    return re.sub(r"\$([A-Zlx])", lambda m: simple[m[1]][rust], text)


def T(gti: str = "", rust: str = ""):
    """A template for both languages."""
    return lambda c: Pair(_expand(gti.strip("\n"), c, 0), _expand(rust.strip("\n"), c, 1))


@dataclass(frozen=True)
class Shape:
    name: str
    variants: tuple[Route, ...]
    # How the structure of the Rust program differs, if it does.
    approximate: str = ""
    # Cases that add a kind, accepted or rejected, which the chosen ones lack.
    also: tuple[str, ...] = ()


@dataclass(frozen=True)
class Group:
    mapping: str
    shapes: tuple[Shape, ...]


OUT = Pair("(out.size() > 0u64 ? 1 : 2)", "if out.len() > 0 { 1 } else { 2 }")
UNUSED = Pair("1", "1")
NONE = T()
FIRST = Pair("read(out[0u64])", "read(&out[0])")
COPYABLE = ("class", "nested", "enum", "enum_class")
ONE = ("class",)


def variant(name: str, functions, before, store, read: Pair, whole: Pair | None = UNUSED,
            **options) -> Route:
    """A route whose `whole` use is, by default, no use at all after the store."""
    return Route(name, functions, before, store, read, whole=whole, **options)


def vector(of: str, rust: str = "Vec<_>"):
    return T(f"mut std::vector<{of}> out{{}};", f"let mut out: {rust} = Vec::new();")


# Destructors ---------------------------------------------------------------------

def guard(body: str | None, rust_body: str = "") -> tuple[str, str]:
    return (
        "class Guard<lifetime a> {\npublic:\n  mut $H(a) item;\n  mut int seen = 0;\n"
        "  Guard(mut $H(a) item) : item(std::move(item)) {}\n"
        + (f"  ~Guard() {{ {body} }}\n" if body is not None else "") + "};\n",
        "struct Guard<'a> { item: $H(a), seen: i32 }\n"
        "impl<'a> Guard<'a> { fn new(item: $H(a)) -> Self { Guard { item, seen: 0 } } }\n"
        + (f"impl<'a> Drop for Guard<'a> {{ fn drop(&mut self) {{ {rust_body} }} }}\n"
           if body is not None else ""))


READS = guard("this.seen = read(this.item);", "self.seen = read(&self.item);")
IGNORES = guard("this.seen = 1;", "self.seen = 1;")
PLAIN = guard(None)


def guards(name: str, parts: tuple[str, str]) -> Route:
    return variant(name, T(*parts), vector("Guard<_>"),
                   T("out.push_back(Guard<_>($M($O;_)));", "out.push(Guard::new($M($O;_)));"),
                   Pair("read(out[0u64].item)", "read(&out[0].item)"))


def setters(name: str, body: str | None, rust_body: str = "") -> Route:
    return variant(name, T(
        "class Setter<lifetime a> {\npublic:\n  $X target;\n  mut int seen = 0;\n"
        "  Setter($X target) : target(target) {}\n"
        + (f"  ~Setter() {{ {body} }}\n" if body is not None else "") + "};",
        "struct Setter<'a> { target: $X, seen: i32 }\n"
        "impl<'a> Setter<'a> { fn new(target: $X) -> Self { Setter { target, seen: 0 } } }\n"
        + (f"impl<'a> Drop for Setter<'a> {{ fn drop(&mut self) {{ {rust_body} }} }}"
           if body is not None else "")),
        vector("Setter<_>"), T("out.push_back(Setter<_>($W));", "out.push(Setter::new($W));"),
        T("$D(out[0u64].target)", "$D(out[0].target)"), holders=ONE, exclusive=True)


def flushes(name: str, item: str, never: bool) -> Route:
    return variant(name, T(
        "class Flush<lifetime a, lifetime b, lifetime s> {\n"
        f"  mut std::vector<$H(a)>&<s> sink;\n  $H({item}) item;\npublic:\n"
        f"  Flush(mut std::vector<$H(a)>&<s> sink, $H({item}) item) : sink(sink), item(item) {{}}\n"
        "  ~Flush() { this.sink.push_back(this.item); }\n};",
        f"struct Flush<'a, 'b, 's> {{ sink: &'s mut Vec<$H(a)>, item: $H({item}), "
        "both: std::marker::PhantomData<&'b ()> }\n"
        "impl<'a, 'b, 's> Drop for Flush<'a, 'b, 's> "
        "{ fn drop(&mut self) { self.sink.push(self.item.clone()); } }"),
        vector("$H(_)"),
        T("{ Flush<_, _, _> f{out, $M($O;_)}; }",
          "{ let f = Flush { sink: &mut out, item: $M($O;_), both: std::marker::PhantomData }; }"),
        FIRST, OUT, holders=COPYABLE, never=never, unrelated=never)


GUARD = "Guard<_>($M($O;_))", "Guard::new($M($O;_))"


def box_of(name: str, inner: str) -> tuple[str, str]:
    """A class with one field."""
    return (f"class {name}<lifetime a> {{\npublic:\n  mut {inner} item;\n"
            f"  {name}(mut {inner} item) : item(std::move(item)) {{}}\n}};\n",
            f"struct {name}<'a> {{ item: {inner.replace('<a>', "<'a>")} }}\n")


def deep(levels: int) -> tuple[str, str, str, str]:
    parts = [box_of(f"Deep{i}", f"Deep{i - 1}<a>" if i > 1 else "Guard<a>") for i in range(1, levels + 1)]
    gti, rust = GUARD
    for i in range(1, levels + 1):
        gti, rust = f"Deep{i}<_>({gti})", f"Deep{i} {{ item: {rust} }}"
    return ("".join(a for a, _ in parts), "".join(b for _, b in parts), f"out.push_back({gti});",
            f"out.push({rust});")


# What the list holds, in GTI; what declares it; and how a guard gets into it.
NESTED = {
    "one_deep": ("Deep1<_>", *deep(1)), "three_deep": ("Deep3<_>", *deep(3)),
    "24_deep": ("Deep24<_>", *deep(24)),
    "in_list": ("Bunch<_>",
                "class Bunch<lifetime a> {\npublic:\n  mut std::vector<Guard<a>> items{};\n  Bunch() = default;\n};\n",
                "struct Bunch<'a> { items: Vec<Guard<'a>> }\n",
                f"mut Bunch<_> b{{}}; b.items.push_back({GUARD[0]}); out.push_back(std::move(b));",
                f"let mut b = Bunch {{ items: Vec::new() }}; b.items.push({GUARD[1]}); out.push(b);"),
    "in_enum": ("Deep1<_>", "enum Case<lifetime a> { none, some(Guard<a> guard) };\n" + box_of("Deep1", "Case<a>")[0],
                "enum Case<'a> { None, Some(Guard<'a>) }\n" + box_of("Deep1", "Case<a>")[1],
                f"out.push_back(Deep1<_>(Case<_>::some({GUARD[0]})));",
                f"out.push(Deep1 {{ item: Case::Some({GUARD[1]}) }});"),
    "in_base": ("Derived<_>",
                "class Derived<lifetime a> : public Guard<a> {\npublic:\n"
                "  Derived(mut $H(a) item) : Guard<a>(std::move(item)) {}\n};\n",
                "struct Derived<'a> { base: Guard<'a> }\n", "out.push_back(Derived<_>($M($O;_)));",
                f"out.push(Derived {{ base: {GUARD[1]} }});"),
    "in_generic": ("Any<Guard<_>>",
                   "class Any<T> {\npublic:\n  mut T item;\n  Any(mut T item) : item(std::move(item)) {}\n};\n",
                   "struct Any<T> { item: T }\n", f"out.push_back(Any<Guard<_>>({GUARD[0]}));",
                   f"out.push(Any {{ item: {GUARD[1]} }});"),
    "in_lists": ("std::vector<std::vector<Guard<_>>>", "", "",
                 f"mut std::vector<Guard<_>> a{{}}; a.push_back({GUARD[0]}); "
                 "mut std::vector<std::vector<Guard<_>>> b{}; b.push_back(std::move(a)); out.push_back(std::move(b));",
                 f"let a = vec![{GUARD[1]}]; let b = vec![a]; out.push(b);"),
    "tree": ("Tree<_>",
             "class Tree<lifetime a> {\npublic:\n  mut Guard<a> item;\n  mut std::vector<Tree<a>> kids{};\n"
             "  Tree(mut Guard<a> item) : item(std::move(item)) {}\n};\n",
             "struct Tree<'a> { item: Guard<'a>, kids: Vec<Tree<'a>> }\n",
             f"out.push_back(Tree<_>({GUARD[0]}));", f"out.push(Tree {{ item: {GUARD[1]}, kids: Vec::new() }});"),
    "tree_leaves": ("Tree<_>",
                    "class Tree<lifetime a> {\npublic:\n  mut std::vector<Tree<a>> kids{};\n"
                    "  mut std::vector<Guard<a>> leaves{};\n  Tree() = default;\n};\n",
                    "struct Tree<'a> { kids: Vec<Tree<'a>>, leaves: Vec<Guard<'a>> }\n",
                    f"mut Tree<_> t{{}}; t.leaves.push_back({GUARD[0]}); out.push_back(std::move(t));",
                    f"let mut t = Tree {{ kids: Vec::new(), leaves: Vec::new() }}; t.leaves.push({GUARD[1]}); out.push(t);"),
    "mutual": ("Odd<_>",
               "class Odd<lifetime a> {\npublic:\n  mut std::vector<Even<a>> evens{};\n"
               "  Odd() = default;\n};\nclass Even<lifetime a> {\npublic:\n  mut std::vector<Odd<a>> odds{};\n"
               "  mut Guard<a> item;\n  Even(mut Guard<a> item) : item(std::move(item)) {}\n};\n",
               "struct Odd<'a> { evens: Vec<Even<'a>> }\nstruct Even<'a> { odds: Vec<Odd<'a>>, item: Guard<'a> }\n",
               f"mut Odd<_> odd{{}}; odd.evens.push_back(Even<_>({GUARD[0]})); out.push_back(std::move(odd));",
               f"let mut odd = Odd {{ evens: Vec::new() }}; odd.evens.push(Even {{ odds: Vec::new(), item: {GUARD[1]} }}); "
               "out.push(odd);"),
    # The guard holds the first lifetime, and in a child the second.
    "swapped": ("Swap<_, _>",
                "class Swap<lifetime a, lifetime b> {\npublic:\n  mut Guard<a> item;\n  $H(b) other;\n"
                "  mut std::vector<Swap<b, a>> kids{};\n"
                "  Swap(mut Guard<a> item, $H(b) other) : item(std::move(item)), other(other) {}\n};\n",
                "struct Swap<'a, 'b> { item: Guard<'a>, other: $H(b), kids: Vec<Swap<'b, 'a>> }\n",
                "out.push_back(Swap<_, _>(Guard<_>($M($V;_)), $M($O;_)));",
                "out.push(Swap { item: Guard::new($M($V;_)), other: $M($O;_), kids: Vec::new() });")}


def nested_guards() -> tuple[Route, ...]:
    """A guard deep inside what a list holds. Nothing reads it but its destructor."""
    routes = []
    for name, (kind, gti, rust, store, rust_store) in NESTED.items():
        for what, parts in (("reads", READS), ("plain", PLAIN)):
            routes.append(variant(f"{name}_{what}", T(parts[0] + gti, parts[1] + rust), vector(kind),
                                  T(f"{{ {store} }}", f"{{ {rust_store} }}"), OUT, holders=ONE,
                                  imports=("std.utility",), second="keeps" if name == "swapped" else ""))
    for name, body, rust_body, after, rust_after in (
            ("by_function", "this.seen = peek(this);", "self.seen = peek(self);",
             "int peek<lifetime a>(Guard<a>& g) { return read(g.item); }\n",
             "fn peek<'a>(g: &Guard<'a>) -> i32 { read(&g.item) }\n"),
            ("by_method", "this.seen = this.get();", "self.seen = self.get();", "",
             "impl<'a> Guard<'a> { fn get(&self) -> i32 { read(&self.item) } }\n")):
        parts = guard(body, rust_body)
        gti = parts[0] if after else parts[0].replace("  ~Guard()", "  int get() { return read(this.item); }\n  ~Guard()")
        routes.append(variant(name, T(gti + after, parts[1] + rust_after), vector("Guard<_>"),
                              T(f"out.push_back({GUARD[0]});", f"out.push({GUARD[1]});"), OUT, holders=ONE))
    return tuple(routes)


DESTRUCTORS = Group(
    "`~T()` is `impl Drop for T`. Both run at the end of the scope and on replacement, "
    "before the fields end.", (
        Shape("drop_reads", (
            guards("reads", READS), guards("ignores", IGNORES), guards("plain", PLAIN),
            variant("in_field",
                    T(READS[0] + "struct Keep<lifetime a> {\n  Guard<a> guard;\n"
                      "  Keep(mut Guard<a> guard) : guard(std::move(guard)) {}\n};",
                      READS[1] + "struct Keep<'a> { guard: Guard<'a> }"),
                    vector("Keep<_>"),
                    T("out.push_back(Keep<_>(Guard<_>($M($O;_))));",
                      "out.push(Keep { guard: Guard::new($M($O;_)) });"),
                    Pair("read(out[0u64].guard.item)", "read(&out[0].guard.item)")),
            variant("in_unique", T(*READS), vector("std::unique_ptr<Guard<_>>"),
                    T("out.push_back(std::make_unique<Guard<_>>($M($O;_)));",
                      "out.push(Box::new(Guard::new($M($O;_))));"),
                    Pair("read(out[0u64]->item)", "read(&out[0].item)"),
                    imports=("std.memory",)))),
        Shape("drop_nested", nested_guards()),
        Shape("drop_on_replace", tuple(
            variant(name, T(*parts), T("mut Guard<_> g = Guard<_>($M($V;_));",
                                       "let mut g = Guard::new($M($V;_));"),
                    T("g = Guard<_>($M($O;_));", "g = Guard::new($M($O;_));"),
                    Pair("read(g.item)", "read(&g.item)"),
                    # A class with a destructor and a checked reference is not assignable.
                    excludes=lambda owner, holder, parts=parts: owner.leaf is not TEXT
                    and holder != "list" and parts is not PLAIN, assigns=True,
                    second="replaces",
                    finish=T("g = Guard<_>($M($V;_));", "g = Guard::new($M($V;_));"))
            for name, parts in (("reads", READS), ("ignores", IGNORES), ("plain", PLAIN)))),
        Shape("drop_ends_first", (
            *(variant(name, T(*parts), T("mut int result = 1;", "let mut result = 1;"),
                      T("{ Guard<_> g{$M($O;_)}; result = read(g.item); }",
                        "{ let g = Guard::new($M($O;_)); result = read(&g.item); }"),
                      Pair("result", "result"))
              for name, parts in (("reads", READS), ("plain", PLAIN))),
            variant("late_owner", T(*READS), T("mut int result = 1;", "let mut result = 1;"),
                    T("{ mut std::vector<Guard<_>> gs{}; $L gs.push_back(Guard<_>($M($l;_)));"
                      " result = read(gs[0u64].item); }",
                      "{ let mut gs = Vec::new(); $L gs.push(Guard::new($M($l;_)));"
                      " result = read(&gs[0].item); }"),
                    Pair("result", "result"), never=True, inner=True))),
        Shape("drop_through_mut", (
            setters("writes", "$S(this.target)", "$S(self.target)"),
            setters("reads", "this.seen = $D(this.target);", "self.seen = $D(self.target);"),
            setters("plain", None)),
              also=("int/class/drop_through_mut.reads/once/none/value",
                    "string/class/drop_through_mut.plain/once/none/value")),
        Shape("drop_stores", (flushes("same", "a", False), flushes("unrelated", "b", True))),
    ))


# Closures ------------------------------------------------------------------------

HOLD = "mut $H(_) c = $M($O;_);\n  ", "let mut c = $M($O;_);\n  "
KEEP = ("void keep<lifetime a>(mut std::vector<$H(a)>& out, $P x) {\n  out.push_back($M(x;a));\n}\n",
        "fn keep<'a>(out: &mut Vec<$H(a)>, x: $P) {\n  out.push($M(x;a));\n}\n")
FUNCTIONS = T("mut std::vector<std::function<int()>> out{};",
              "let mut out: Vec<Box<dyn Fn() -> i32 + '_>> = Vec::new();")
CALL_FIRST = Pair("out[0u64]()", "out[0]()")
PUSH = "mut auto push = [mut &out]($E x) { out.push_back($M(x;_)); };"


def makes(name: str, store: str, rust: str, functions=NONE, read=Pair("call()", "call()"),
          **options) -> Route:
    """Not repeatable: the borrow and what keeps it are made in the same scope."""
    return variant(name, functions, NONE, T(store, rust), read, repeatable=False, **options)

# A stored callable that swaps its two arguments. Nothing in its type says that it does.
LISTS = ("(mut std::vector<$H(e)>&, mut std::vector<$H(e)>&)",
         "(&mut Vec<$H(x)>, &mut Vec<$H(x)>) -> i32")
SWAPS = ("[](mut std::vector<$H(e)>& a, mut std::vector<$H(e)>& b) -> int { a.swap(b); return 1; }",
         "Box::new(|a, b| { std::mem::swap(a, b); 1 })")
FUNCTION = (f"std::function<int{LISTS[0]}>", f"Box<dyn for<'x> Fn{LISTS[1]}>")
MOVE_ONLY = (f"std::move_only_function<int{LISTS[0]} mut>", f"Box<dyn for<'x> FnMut{LISTS[1]}>")
FILL = ("mut std::vector<$H(_)> from{}; from.push_back($M($O;_));",
        "let mut from = Vec::new(); from.push($M($O;_));")


def swapped(name: str, functions: tuple[str, str], gti: str, rust: str) -> Route:
    """The borrow gets into `out` only by a call of a stored callable."""
    return variant(name, T(*functions), vector("$H(_)"),
                   T(f"{{ {gti} }}", f"{{ {rust} }}"), FIRST, OUT,
                   imports=("std.functional", "std.utility"))


CLOSURES = Group(
    "`[c]` is a `move` closure over a copy, `[&o]` and `[mut &o]` are closures that borrow. "
    "`std::function` is `Box<dyn Fn>`, `std::function_ref` is `&dyn Fn` and "
    "`std::function_ptr` is `fn`. GTI infers which arguments a callable may keep; Rust has "
    "`for<'x>` in the type.", (
        Shape("capture_copy", (
            makes("read", HOLD[0] + "auto call = [c]() -> int { return read(c); };",
                  HOLD[1] + "let call = move || read(&c);", holders=COPYABLE),
            makes("copied", HOLD[0] + "auto first = [c]() -> int { return read(c); };\n"
                  "  auto call = first;",
                  HOLD[1] + "let first = move || read(&c);\n  let call = first;", holders=COPYABLE),
            makes("nested", HOLD[0] + "auto inner = [c]() -> int { return read(c); };\n"
                  "  auto call = [inner]() -> int { return inner(); };",
                  HOLD[1] + "let inner = move || read(&c);\n  let call = move || inner();",
                  holders=COPYABLE),
            makes("applied", HOLD[0] + "auto call = [c]() -> int { return read(c); };",
                  HOLD[1] + "let call = move || read(&c);",
                  T("int apply<G>(G fn) { return fn(); }",
                    "fn apply<G: Fn() -> i32>(f: G) -> i32 { f() }"),
                  Pair("apply(call)", "apply(call)"), whole=None, holders=COPYABLE)),
              also=("int/nested/capture_copy.read/once/write/value",
                    "int/class/capture_copy.copied/once/write/value")),
        Shape("capture_reference", (
            # `[&o]` borrows all of `o`. A Rust closure would borrow only the field that it reads.
            makes("owner", "auto call = [&o]() -> int { return $R($O); };",
                  "let call = || { let _all = &o; $R($O) };", holders=ONE),
            makes("holder", HOLD[0] + "auto call = [&c]() -> int { return read(c); };",
                  HOLD[1] + "let call = || read(&c);"),
            makes("function_ref",
                  HOLD[0] + "auto fn = [&c]() -> int { return read(c); };\n"
                  "  std::function_ref<int()> call{fn};",
                  HOLD[1] + "let f = || read(&c);\n  let call: &dyn Fn() -> i32 = &f;",
                  imports=("std.functional",)),
            makes("changes", "mut auto change = [mut &o]() -> int { $S($W) return 1; };",
                  "let mut change = || { let _all = &mut o; $S($W) 1 };",
                  read=Pair("change()", "change()"), holders=ONE),
            variant("escapes", NONE, FUNCTIONS,
                    T("{ int local = 1; out.push_back(std::function<int()>("
                      "[&local]() -> int { return local; })); }",
                      "{ let local = 1; out.push(Box::new(|| local)); }"),
                    CALL_FIRST, OUT, never=True, inner=True, repeatable=False, holders=ONE,
                    imports=("std.functional",)))),
        Shape("store_into_capture", (
            variant("direct", NONE, vector("$H(_)"),
                    T(f"{{ {PUSH} push($O); }}", "{ let mut push = |x| out.push($M(x;_)); push($O); }"),
                    FIRST, OUT),
            variant("outside", NONE,
                    T(f"mut std::vector<$H(_)> out{{}};\n  {PUSH}",
                      "let mut out = Vec::new();\n  let mut push = |x| out.push($M(x;_));"),
                    T("push($O);", "push($O);"), FIRST, OUT),
            variant("function_ref", NONE, vector("$H(_)"),
                    T(f"{{ {PUSH}\n    mut std::function_ref<void($E) mut> call{{push}}; call($O); }}",
                      "{ let mut push = |x| out.push($M(x;_));\n"
                      "    let call: &mut dyn FnMut(_) = &mut push; call($O); }"),
                    FIRST, OUT, imports=("std.functional",)),
            variant("local", NONE, vector("$H(_)"),
                    T("{ mut auto push = [mut &out]() { $L out.push_back($M($l;_)); }; push(); }",
                      "{ let mut push = || { $L out.push($M($l;_)); }; push(); }"),
                    FIRST, OUT, never=True, inner=True))),
        Shape("stored_function", (
            makes("local", HOLD[0] + "std::function<int()> call{[c]() -> int { return read(c); }};",
                  HOLD[1] + "let call: Box<dyn Fn() -> i32 + '_> = Box::new(move || read(&c));",
                  holders=COPYABLE, imports=("std.functional",)),
            variant("in_vector", NONE, FUNCTIONS,
                    T("{ $H(_) c = $M($O;_);\n    out.push_back(std::function<int()>("
                      "[c]() -> int { return read(c); })); }",
                      "{ let c = $M($O;_);\n    out.push(Box::new(move || read(&c))); }"),
                    CALL_FIRST, OUT, holders=COPYABLE, imports=("std.functional",)),
            variant("escapes", NONE, FUNCTIONS,
                    T("{ $L $H(_) c = $M($l;_);\n    out.push_back(std::function<int()>("
                      "[c]() -> int { return read(c); })); }",
                      "{ $L let c = $M($l;_);\n    out.push(Box::new(move || read(&c))); }"),
                    CALL_FIRST, OUT, never=True, inner=True, holders=COPYABLE,
                    imports=("std.functional",)))),
        Shape("erased_swap", (
            swapped("result", ("", ""),
                    f"mut {MOVE_ONLY[0]} call{{{SWAPS[0]}}}; {FILL[0]} int done = call(out, from);",
                    f"let mut call: {MOVE_ONLY[1]} = {SWAPS[1]}; {FILL[1]} call(&mut out, &mut from);"),
            swapped("field", (
                f"class Keeper {{\npublic:\n  mut {MOVE_ONLY[0]} call;\n"
                f"  Keeper(mut {MOVE_ONLY[0]} call) : call(std::move(call)) {{}}\n}};\n",
                f"struct Keeper {{ call: {MOVE_ONLY[1]} }}\n"),
                    f"mut Keeper keeper{{{MOVE_ONLY[0]}({SWAPS[0]})}}; {FILL[0]} "
                    "int done = keeper.call(out, from);",
                    f"let mut keeper = Keeper {{ call: {SWAPS[1]} }}; {FILL[1]} "
                    "(keeper.call)(&mut out, &mut from);"),
            swapped("in_vector", ("", ""),
                    f"mut std::vector<{FUNCTION[0]}> calls{{}}; "
                    f"calls.push_back({FUNCTION[0]}({SWAPS[0]})); {FILL[0]} "
                    "int done = calls[0u64](out, from);",
                    f"let calls: Vec<{FUNCTION[1]}> = vec![{SWAPS[1]}]; {FILL[1]} "
                    "calls[0](&mut out, &mut from);"),
            swapped("captured", ("", ""),
                    f"mut {FUNCTION[0]} first{{{SWAPS[0]}}};\n    mut {MOVE_ONLY[0]} call{{"
                    "[first = std::move(first)](mut std::vector<$H(e)>& a, mut std::vector<$H(e)>& b) -> int "
                    f"{{ return first(a, b); }}}}; {FILL[0]} int done = call(out, from);",
                    f"let first: {FUNCTION[1]} = {SWAPS[1]};\n    let call: {FUNCTION[1]} = "
                    f"Box::new(move |a, b| first(a, b)); {FILL[1]} call(&mut out, &mut from);"),
            swapped("called_by_function", (
                f"int run({FUNCTION[0]}& call, mut std::vector<$H(e)>& a, mut std::vector<$H(e)>& b) "
                "{ return call(a, b); }\n",
                f"fn run<'a>(call: &{FUNCTION[1]}, a: &mut Vec<$H(a)>, b: &mut Vec<$H(a)>) -> i32 "
                "{ call(a, b) }\n"),
                    f"{FUNCTION[0]} call{{{SWAPS[0]}}}; {FILL[0]} int done = run(call, out, from);",
                    f"let call: {FUNCTION[1]} = {SWAPS[1]}; {FILL[1]} run(&call, &mut out, &mut from);"),
            swapped("through_function", (
                f"{FUNCTION[0]} same({FUNCTION[0]} call) {{ return call; }}\n",
                f"fn same(call: {FUNCTION[1]}) -> {FUNCTION[1]} {{ call }}\n"),
                    f"{FUNCTION[0]} call = same({FUNCTION[0]}({SWAPS[0]})); {FILL[0]} "
                    "int done = call(out, from);",
                    f"let call = same({SWAPS[1]}); {FILL[1]} call(&mut out, &mut from);"),
            swapped("assigned", ("", ""),
                    f"mut {FUNCTION[0]} call{{[](mut std::vector<$H(e)>& a, mut std::vector<$H(e)>& b)"
                    f" -> int {{ return 0; }}}};\n    call = {FUNCTION[0]}({SWAPS[0]}); {FILL[0]} "
                    "int done = call(out, from);",
                    f"let mut call: {FUNCTION[1]} = Box::new(|_, _| 0);\n    call = {SWAPS[1]}; "
                    f"{FILL[1]} call(&mut out, &mut from);"))),
        Shape("called_through_value", (
            *(variant(name, T(*KEEP), vector("$H(_)"),
                      T(f"{{ {kind}<void(mut std::vector<$H(e)>&, $E)> call{{keep}}; call(out, $O); }}",
                        f"{{ let call: {rust} = {make}; call(&mut out, $O); }}"),
                      FIRST, OUT, imports=("std.functional",))
              for name, kind, rust, make in (
                  ("pointer", "std::function_ptr", "for<'x> fn(&mut Vec<$H(x)>, $x)", "keep"),
                  ("function", "std::function", "Box<dyn for<'x> Fn(&mut Vec<$H(x)>, $x)>",
                   "Box::new(keep)"))),
            variant("reference", T(*KEEP), vector("$H(_)"),
                    T("{ auto store = [](mut std::vector<$H(e)>& to, $E x) -> void { keep(to, x); };\n"
                      "    std::function_ref<void(mut std::vector<$H(e)>&, $E)> call{store}; "
                      "call(out, $O); }",
                      "{ let call: &dyn for<'x> Fn(&mut Vec<$H(x)>, $x) = &keep; call(&mut out, $O); }"),
                    FIRST, OUT, imports=("std.functional",)),
            variant("generic",
                    T(KEEP[0] + "void run<G, A, B>(G fn, mut A& a, B& b) { fn(a, b); }",
                      KEEP[1] + "fn run<G: Fn(&mut A, B), A, B>(f: G, a: &mut A, b: B) { f(a, b) }"),
                    vector("$H(_)"),
                    T("{ auto call = [](mut std::vector<$H(e)>& to, $E x) -> void { keep(to, x); };"
                      " run(call, out, $O); }", "run(keep, &mut out, $O);"),
                    FIRST, OUT))),
    ))


# Inheritance ---------------------------------------------------------------------

BASE = ("class Base<lifetime a> {\npublic:\n  mut $H(a) item;\n"
        "  Base(mut $H(a) item) : item(std::move(item)) {}\n"
        "  void put(mut $H(a) next) mut { this.item = std::move(next); }\n"
        "  int get() { return read(this.item); }\n};\n"
        "class Derived<lifetime a> : public Base<a> {\npublic:\n"
        "  Derived(mut $H(a) item) : Base<a>(std::move(item)) {}\n"
        "  void put_here(mut $H(a) next) mut { this.item = std::move(next); }\n};\n",
        "struct Base<'a> { item: $H(a) }\nimpl<'a> Base<'a> {\n"
        "  fn new(item: $H(a)) -> Self { Base { item } }\n"
        "  fn put(&mut self, next: $H(a)) { self.item = next; }\n"
        "  fn get(&self) -> i32 { read(&self.item) }\n}\n"
        "struct Derived<'a> { base: Base<'a> }\nimpl<'a> Derived<'a> {\n"
        "  fn new(item: $H(a)) -> Self { Derived { base: Base::new(item) } }\n"
        "  fn put_here(&mut self, next: $H(a)) { self.base.item = next; }\n}\n")
SINK = ("interface Sink<lifetime a> {\n  void put($P x) mut;\n  int get();\n};\n"
        "class List<lifetime a> : public Sink<a> {\npublic:\n  mut std::vector<$H(a)> items{};\n"
        "  List() = default;\n"
        "  void put($P x) mut override { this.items.push_back($M(x;a)); }\n"
        "  int get() override { return this.items.size() > 0u64 ? read(this.items[0u64]) : 1; }\n};\n",
        "trait Sink<'a> { fn put(&mut self, x: $P); fn get(&self) -> i32; }\n"
        "struct List<'a> { items: Vec<$H(a)> }\nimpl<'a> Sink<'a> for List<'a> {\n"
        "  fn put(&mut self, x: $P) { self.items.push($M(x;a)); }\n"
        "  fn get(&self) -> i32 { if self.items.len() > 0 { read(&self.items[0]) } else { 1 } }\n}\n")
GET = Pair("d.get()", "d.base.get()")
# The same classes without a base.
FLAT_BASE = ("class Derived<lifetime a> {\npublic:\n  mut $H(a) item;\n"
             "  Derived(mut $H(a) item) : item(std::move(item)) {}\n"
             "  void put(mut $H(a) next) mut { this.item = std::move(next); }\n"
             "  int get() { return read(this.item); }\n"
             "  void put_here(mut $H(a) next) mut { this.item = std::move(next); }\n};\n")
FLAT_SINK = SINK[0][SINK[0].index("class List"):].replace(" : public Sink<a>", "").replace(
    " override", "")


def derived(name: str, extra=("", ""), store=("", ""), **options) -> Route:
    def route(functions: str, **more) -> Route:
        return variant(name, T(functions, BASE[1] + extra[1]),
                       T("mut Derived<_> d{$M($V;_)};", "let mut d = Derived::new($M($V;_));"),
                       T(*store), GET, assigns=True, second="replaces", **more, **options)
    return route(BASE[0] + extra[0],
                 flat=route(FLAT_BASE + extra[0].replace("Base<a>&", "Derived<a>&")))


# The base makes the holder from the borrow it gets.
LEAF_BASE = tuple(text.replace(old, new).replace(more, "$M(item;a)") for text, old, new, more in (
    (BASE[0][:BASE[0].index("class Derived")], "Base(mut $H(a) item)", "Base($P item)",
     "std::move(item)"),
    (BASE[1][:BASE[1].index("struct Derived")], "fn new(item: $H(a)) -> Self { Base { item } }",
     "fn new(item: $P) -> Self { Base { item: $M(item;a) } }", "$none")))


def unwritten_constructor(name: str = "unwritten_constructor", base=BASE,
                          given: str = "$M(x;a)", **options) -> Route:
    """Only the body of the constructor says that the base gets the borrow (#1417)."""
    def route(functions: str, **more) -> Route:
        return variant(name, T(
            functions, base[1] + "struct Under<'a> { base: Base<'a> }\nimpl<'a> Under<'a> {\n"
            "  fn new(x: $P) -> Self { Under { base: Base::new(" + given + ") } }\n}"),
            NONE, T("Under<_> d{$O};", "let d = Under::new($O);"), GET, None,
            repeatable=False, **more, **options)
    return route(
        base[0] + "class Under<lifetime a> : public Base<a> {\npublic:\n"
        f"  Under($E x) : Base<a>({given}) {{}}\n}};",
        flat=route("class Under<lifetime a> {\npublic:\n  mut $H(a) item;\n"
                   "  Under($E x) : item($M(x;a)) {}\n  int get() { return read(this.item); }\n};"))


def sinks(name: str, extra=("", ""), store=("", ""), **options) -> Route:
    def route(functions: str, **more) -> Route:
        return variant(name, T(functions, SINK[1] + extra[1]),
                       T("mut List<_> l{};", "let mut l = List { items: Vec::new() };"),
                       T(*store), Pair("l.get()", "l.get()"), **more, **options)
    return route(SINK[0] + extra[0],
                 flat=route(FLAT_SINK + extra[0].replace("Sink<a>&", "List<a>&")))


SEND = ("void send<lifetime a>(mut Sink<a>& s, $P x) { s.put(x); }",
        "fn send<'a>(s: &mut dyn Sink<'a>, x: $P) { s.put(x); }")


def bare(gti: str, rust: str):
    """Like `T`; in the Rust text `@E` is the parameter without a lifetime, `@S` with `'s`."""
    def expand(c: Context) -> Pair:
        text, kind = T(gti, rust)(c), c.leaf.param
        return Pair(text.gti.replace("@S", kind.gti.replace("<a>", "<s>")),
                    text.rust.replace("@S", kind.rust.replace("'a", "'s"))
                    .replace("@E", kind.rust.replace("'a ", "")))
    return expand


def overrides(name: str, gti_parameter: str, rust_parameter: str, region: str) -> Route:
    """An override that keeps what the interface does not say it may keep."""
    return variant(name, bare(
        "interface Sink {\n  void put($E x) mut;\n  int get();\n};\n"
        + SINK[0][SINK[0].index("class List"):].replace("public Sink<a>", "public Sink").replace(
            "put($P x)", f"put({gti_parameter} x)").replace("$M(x;a)", f"$M(x;{region})")
        + "void send(mut Sink& s, $E x) { s.put(x); }",
        "trait Sink { fn put(&mut self, x: @E); fn get(&self) -> i32; }\n"
        + SINK[1][SINK[1].index("struct List"):].replace("Sink<'a> for", "Sink for").replace(
            "x: $P)", f"x: {rust_parameter})")
        + "fn send(s: &mut dyn Sink, x: @E) { s.put(x); }"),
        T("mut List<_> l{};", "let mut l = List { items: Vec::new() };"),
        T("send(l, $O);", "send(&mut l, $O);"), Pair("l.get()", "l.get()"),
        never=True, unrelated=True)


def picks_through(name: str, result: str, rust: str, **options) -> Route:
    """The result of the interface's method borrows the receiver, which holds a borrow of `o`."""
    return variant(name, bare(
        "interface Source { $E pick($E hint); };\n"
        "class Fixed<lifetime a> : public Source {\n  $P own;\npublic:\n"
        "  Fixed($P own) : own(own) {}\n"
        f"  $E pick($E hint) override {{ return {result}; }}\n}};\n"
        "@S ask<lifetime s>(Source&<s> src, $E hint) { return src.pick(hint); }",
        "trait Source { fn pick(&self, hint: @E) -> @E; }\nstruct Fixed<'a> { own: $P }\n"
        f"impl<'a> Source for Fixed<'a> {{ fn pick(&self, hint: @E) -> @E {{ {rust} }} }}\n"
        "fn ask<'s>(src: &'s dyn Source, hint: @E) -> @S { src.pick(hint) }"), NONE,
        T("Fixed<_> f{$O};\n  $H(_) c = $M(ask(f, $V);_);",
          "let f = Fixed { own: $O };\n  let c = $M(ask(&f, $V);_);"),
        Pair("read(c)", "read(&c)"), None, repeatable=False, second="keeps", **options)


def picks_one(name: str, gti: str, rust: str, **options) -> Route:
    """The interface's method promises its first argument. `b` is unrelated."""
    return variant(name, T(
        "interface Choice { $P pick<lifetime a, lifetime b>($P x, $Q y); };\n"
        f"class Fixed : public Choice {{\npublic:\n  Fixed() = default;\n  {gti}\n}};",
        "trait Choice { fn pick<'a, 'b>(&self, x: $P, y: $Q) -> $P; }\nstruct Fixed;\n"
        f"impl Choice for Fixed {{ {rust} }}"), NONE,
        T("Fixed f{};\n  Choice& from = f;\n  $H(_) c = $M(from.pick($O, $V);_);",
          "let f = Fixed;\n  let from: &dyn Choice = &f;\n  let c = $M(from.pick($O, $V);_);"),
        Pair("read(c)", "read(&c)"), None, repeatable=False, holders=ONE, **options)


OTHER = dict(never=True, unrelated=True, twin="override_promises.same")
PROMISES = Shape("override_promises", (
    picks_one("same", "$P pick<lifetime a, lifetime b>($P x, $Q y) override { return x; }",
              "fn pick<'a, 'b>(&self, x: $P, y: $Q) -> $P { x }"),
    picks_one("renamed", "$Q pick<lifetime b, lifetime a>($Q x, $P y) override { return x; }",
              "fn pick<'b, 'a>(&self, x: $Q, y: $P) -> $Q { x }"),
    picks_one("returns_other", "$Q pick<lifetime a, lifetime b>($P x, $Q y) override { return y; }",
              "fn pick<'a, 'b>(&self, x: $P, y: $Q) -> $Q { y }", **OTHER),
    picks_one("same_text", "$P pick<lifetime a, lifetime b>($P x, $Q y) override { return y; }",
              "fn pick<'a, 'b>(&self, x: $P, y: $Q) -> $P { y }", **OTHER),
    picks_one("renamed_returns_other", "$P pick<lifetime b, lifetime a>($Q x, $P y) override { return y; }",
              "fn pick<'b, 'a>(&self, x: $Q, y: $P) -> $P { y }", **OTHER)))


def consumed(method: str, destructor: str, stored: str, receiver: str) -> Route:
    """A `&&` method returns a borrow through the stored reference of an object that ends (#1438).

    The destructor writes through that reference after the call, while the borrow is in use.
    One that only reads does no harm. Rust can't move a base out of a type with `Drop`, so its
    method belongs to the outer struct; that struct holds the base and has the destructor.
    """
    writes = stored == "mut"
    holds, name = destructor == "field", "guard.to" if destructor == "field" else "to"
    kind = "mut Box&<o>" if writes else "Box&<o>"
    body = "this.to.value = 99;" if writes else "int seen = this.to.value;"
    rust_kind = "&'o mut Box" if writes else "&'o Box"

    def end(where: str, of: str) -> str:
        return f"  ~{of}() {{ {body} }}\n" if where == destructor else ""

    def rust_end(of: str, path: str) -> str:
        act = f"self.{path}.value = 99;" if writes else f"let seen = self.{path}.value;"
        return f"impl Drop for {of}<'_> {{ fn drop(&mut self) {{ {act} }} }}\n"

    getter = f"  int&<o> consumed() && {{ return this.{name}.value; }}\n"
    gti = "struct Box {\n  mut int value;\n  Box(int value) : value(value) {}\n};\n"
    if holds:
        gti += (f"class Guard<lifetime o> {{\npublic:\n  {kind} to;\n  Guard({kind} to) : to(to) {{}}\n"
                + end("field", "Guard") + "};\n")
    gti += ("class Holder<lifetime o> {\nprotected:\n"
            + ("  mut Guard<o> guard;\n" if holds else f"  {kind} to;\n")
            + f"public:\n  Holder({kind} to) : {'guard(Guard<o>(to))' if holds else 'to(to)'} {{}}\n"
            + end("base", "Holder") + (getter if method == "base" else "") + "};\n"
            f"class Loud<lifetime o> : public Holder<o> {{\npublic:\n  Loud({kind} to) : Holder<o>(to) {{}}\n"
            + end("derived", "Loud") + (getter if method == "derived" else "") + "};")
    path, guarded = "base.guard.to" if holds else "base.to", "guard: Guard<'o>"
    rust = (f"struct Box {{ value: i32 }}\nstruct Guard<'o> {{ to: {rust_kind} }}\n"
            f"struct Holder<'o> {{ {guarded if holds else 'to: ' + rust_kind} }}\nstruct Loud<'o> {{ base: Holder<'o> }}\n"
            + (rust_end("Guard", "to") if holds else "")
            + (rust_end("Loud", path) if destructor in ("base", "derived") else "")
            + f"impl<'o> Loud<'o> {{ fn consumed(self) -> &'o i32 {{ &self.{path}.value }} }}")
    borrow = "&mut kept" if writes else "&kept"
    inner = f"guard: Guard {{ to: {borrow} }}" if holds else f"to: {borrow}"
    made = f"Loud {{ base: Holder {{ {inner} }} }}"
    call = (("int& r = Loud<_>(kept).consumed();", f"let r = {made}.consumed();")
            if receiver == "temporary" else
            ("mut Loud<_> loud{kept};\n  int& r = std::move(loud).consumed();",
             f"let loud = {made};\n  let r = loud.consumed();"))
    wrong = writes and destructor != "none"
    return variant(f"{method}_{destructor}_{stored}_{receiver}", T(gti, rust), NONE, T(
        "mut Box kept{3};\n  " + call[0], "let mut kept = Box { value: 3 };\n  " + call[1]),
        Pair("r", "*r"), None, repeatable=False, inner=True, never=wrong, owners=("int",),
        holders=ONE, twin=f"consumed.{method}_none_{stored}_{receiver}" if wrong else "")


def initialized_base(name: str, functions: tuple[str, str], good: tuple[str, str], wrong: tuple[str, str],
                     shape: str = "base_initializer", changed: tuple[str, str] | None = None,
                     unrelated: bool = False) -> tuple[Route, Route]:
    """An object whose constructor hands something to its base, or another whole program, used right and wrong.
    `n` is the result. With `changed`, the wrong program has these functions instead. It is `unrelated`
    if rustc blames only a function's signature."""
    def route(ending: str, steps: tuple[str, str], never: bool) -> Route:
        return variant(name + ending, T(*(changed if changed and never else functions)), NONE, T(*steps), Pair("n", "n"),
                       None, repeatable=False, inner=True, never=never, unrelated=unrelated and never, owners=("int",), holders=ONE,
                       imports=("std.functional",) * bool(changed) + ("std.utility", "std.vector"),
                       twin=f"{shape}.{name}" if never else "")
    return route("", good, False), route("_wrong", wrong, True)


def base_of(kind: tuple[str, str], base: tuple[str, str] = ("", ""), derived: tuple[str, str] = ("", ""),
            levels: int = 1) -> tuple[str, str]:
    """Classes that hand one borrow down to `Base`, with more members for the base and the last one."""
    gti = (f"class Base<lifetime a> {{\npublic:\n  {kind[0]} kept;\n  Base({kind[0]} kept) : kept(kept) {{}}\n{base[0]}}};\n")
    rust = (f"struct Base<'a> {{ kept: {kind[1]} }}\n"
            f"impl<'a> Base<'a> {{ fn new(kept: {kind[1]}) -> Self {{ Base {{ kept }} }} }}\n{base[1]}")
    below = "Base"
    for level in range(levels):
        name, last = f"Level{level}" if level + 1 < levels else "Derived", level + 1 == levels
        gti += (f"class {name}<lifetime a> : public {below}<a> {{\npublic:\n  {name}({kind[0]} kept) : {below}<a>(kept) {{}}\n"
                f"{derived[0] if last else ''}}};\n")
        rust += (f"struct {name}<'a> {{ base: {below}<'a> }}\nimpl<'a> {name}<'a> {{\n"
                 f"  fn new(kept: {kind[1]}) -> Self {{ {name} {{ base: {below}::new(kept) }} }}\n{derived[1] if last else ''}}}\n")
        below = name
    return gti.rstrip(), rust.rstrip()


LIST_KIND = ("mut std::vector<int>&<a>", "&'a mut Vec<i32>")
A_LIST = ("mut std::vector<int> list{};\n  list.push_back(1);\n  ", "let mut list = vec![1];\n  ")


def on_list(gti: str, rust: str) -> tuple[str, str]:
    return A_LIST[0] + gti, A_LIST[1] + rust


SEEN = ("struct Seen<lifetime a> {\n  int&<a> to;\n  Seen(int&<a> to) : to(to) {}\n};\n", "struct Seen<'a> { to: &'a i32 }\n")

OPEN_SHELF = (SEEN[0] + "class Shelf<T> {\npublic:\n  mut T kept;\n  Shelf(T kept) : kept(kept) {}\n"
         "  T& last() { return this.kept; }\n  mut T& edit() mut { return this.kept; }\n};\n",
         SEEN[1] + "struct Shelf<T> { kept: T }\nimpl<T> Shelf<T> {\n  fn new(kept: T) -> Self { Shelf { kept } }\n"
         "  fn last(&self) -> &T { &self.kept }\n  fn edit(&mut self) -> &mut T { &mut self.kept }\n}\n")


def selected(result: str) -> tuple[str, str]:
    return (OPEN_SHELF[0] + f"int&<{result}> number<lifetime a, lifetime b>(Shelf<Seen<a>>&<b> shelf) {{ return shelf.last().to; }}",
            OPEN_SHELF[1] + f"fn number<'a, 'b>(shelf: &'b Shelf<Seen<'a>>) -> &'{result} i32 {{ shelf.last().to }}")


# The reference that a selected object holds, not a borrow of that object.
SELECTED_REFERENCES = tuple(route for pair in (
    initialized_base("returned", selected("a"),
                     ("int x = 1;\n  int y = 2;\n  mut Shelf<Seen<_>> shelf{Seen(x)};\n  int& r = number(shelf);\n"
                      "  shelf.edit() = Seen(y);\n  int n = r;",
                      "let x = 1;\n  let y = 2;\n  let mut shelf = Shelf::new(Seen { to: &x });\n  let r = number(&shelf);\n"
                      "  *shelf.edit() = Seen { to: &y };\n  let n = *r;"),
                     ("mut int x = 1;\n  mut Shelf<Seen<_>> shelf{Seen(x)};\n  int& r = number(shelf);\n  x = 2;\n  int n = r;",
                      "let mut x = 1;\n  let mut shelf = Shelf::new(Seen { to: &x });\n  let r = number(&shelf);\n  x = 2;\n"
                      "  let n = *r;"), "selected_reference"),
    initialized_base("for_the_shelf", selected("b"),
                     ("int x = 1;\n  int y = 2;\n  mut Shelf<Seen<_>> shelf{Seen(x)};\n  int n = number(shelf);\n"
                      "  shelf.edit() = Seen(y);",
                      "let x = 1;\n  let y = 2;\n  let mut shelf = Shelf::new(Seen { to: &x });\n  let n = *number(&shelf);\n"
                      "  *shelf.edit() = Seen { to: &y };"),
                     ("int x = 1;\n  int y = 2;\n  mut Shelf<Seen<_>> shelf{Seen(x)};\n  int& r = number(shelf);\n"
                      "  shelf.edit() = Seen(y);\n  int n = r;",
                      "let x = 1;\n  let y = 2;\n  let mut shelf = Shelf::new(Seen { to: &x });\n  let r = number(&shelf);\n"
                      "  *shelf.edit() = Seen { to: &y };\n  let n = *r;"), "selected_reference"),
) for route in pair)

def run_by_base(name: str, generic: bool) -> tuple[Route, Route]:
    """A base whose destructor calls what its derived object hands down, with a borrow of a local.

    The wrong callable takes only borrows that last for the whole program.
    """
    bound = "F: Fn(&i32) -> i32"
    base = ("class Base<F> {\npublic:\n  F run;\n  Base(F run) : run(std::move(run)) {}\n"
            "  ~Base() { int own = 1; F call = this.run; int same = call(own); }\n};\n",
            f"struct Base<{bound}> {{ run: F }}\n"
            f"impl<{bound}> Base<F> {{ fn new(run: F) -> Self {{ Base {{ run }} }} }}\n"
            f"impl<{bound}> Drop for Base<F> {{ fn drop(&mut self) {{ let own = 1; let same = (self.run)(&own); }} }}\n")

    def program(takes: str, rust_takes: str) -> tuple[tuple[str, str], tuple[str, str]]:
        gti, rust = f"std::function_ptr<int({takes})>", f"fn({rust_takes}) -> i32"
        derived = (("class Derived<F> : public Base<F> {\npublic:\n  Derived(F run) : Base<F>(std::move(run)) {}\n};",
                    f"struct Derived<{bound}> {{ base: Base<F> }}\n"
                    f"impl<{bound}> Derived<F> {{ fn new(run: F) -> Self {{ Derived {{ base: Base::new(run) }} }} }}") if generic else
                   (f"class Derived : public Base<{gti}> {{\npublic:\n  Derived({gti} run) : Base<{gti}>(std::move(run)) {{}}\n}};",
                    f"struct Derived {{ base: Base<{rust}> }}\n"
                    f"impl Derived {{ fn new(run: {rust}) -> Self {{ Derived {{ base: Base::new(run) }} }} }}"))
        return ((f"int use({takes} x) {{ return x; }}\n{base[0]}{derived[0]}",
                 f"fn use_it(x: {rust_takes}) -> i32 {{ *x }}\n{base[1]}{derived[1]}"),
                (f"{{ {gti} run{{use}}; Derived{f'<{gti}>' if generic else ''} d{{run}}; }}\n  int n = 1;",
                 f"{{ let run: {rust} = use_it; let d = Derived::new(run); }}\n  let n = 1;"))

    good, wrong = program("int&", "&i32"), program("int&<static>", "&'static i32")
    return initialized_base(name, good[0], good[1], wrong[1], changed=wrong[0], unrelated=not generic)


BASE_INITIALIZERS = tuple(route for pair in (
    run_by_base("callable", False),
    run_by_base("generic_callable", True),
    initialized_base("list", base_of(LIST_KIND),
                on_list("{ mut Derived<_> d{list}; d.kept.push_back(2); }\n  int n = list[1u64];",
                        "{ let d = Derived::new(&mut list); d.base.kept.push(2); }\n  let n = list[1];"),
                on_list("mut Derived<_> d{list};\n  int n = list[0u64];\n  d.kept.push_back(2);",
                        "let d = Derived::new(&mut list);\n  let n = list[0];\n  d.base.kept.push(2);")),
    initialized_base("three_levels", base_of(LIST_KIND, levels=3),
                on_list("{ mut Derived<_> d{list}; d.kept.push_back(2); }\n  int n = list[1u64];",
                        "{ let d = Derived::new(&mut list); d.base.base.base.kept.push(2); }\n  let n = list[1];"),
                on_list("mut Derived<_> d{list};\n  int n = list[0u64];\n  d.kept.push_back(2);",
                        "let d = Derived::new(&mut list);\n  let n = list[0];\n  d.base.base.base.kept.push(2);")),
    initialized_base("destructor", base_of(LIST_KIND, ("  ~Base() { this.kept.push_back(2); }\n",
                                            "impl<'a> Drop for Base<'a> { fn drop(&mut self) { self.kept.push(2); } }\n"), levels=2),
                on_list("{ Derived<_> d{list}; }\n  int n = list[1u64];",
                        "{ let d = Derived::new(&mut list); }\n  let n = list[1];"),
                on_list("Derived<_> d{list};\n  int n = list[0u64];",
                        "let d = Derived::new(&mut list);\n  let n = list[0];")),
    initialized_base("virtual_destructor", base_of(
        LIST_KIND, ("  virtual int go() { return 1; }\n  ~Base() { this.kept.push_back(2); }\n",
               "impl<'a> Go for Base<'a> { fn go(&self) -> i32 { 1 } }\n"
               "impl<'a> Drop for Base<'a> { fn drop(&mut self) { self.kept.push(2); } }\ntrait Go { fn go(&self) -> i32; }\n"),
        ("  int go() override { return 2; }\n", "  fn go(&self) -> i32 { 2 }\n"), levels=2),
                on_list("mut int n = 0;\n  { Derived<_> d{list}; n = d.go(); }\n  n = n + list[1u64];",
                        "let mut n = 0;\n  { let d = Derived::new(&mut list); n = d.go(); }\n  n = n + list[1];"),
                on_list("Derived<_> d{list};\n  int n = list[0u64] + d.go();",
                        "let d = Derived::new(&mut list);\n  let n = list[0] + d.go();")),
    initialized_base("generic", (
        SEEN[0] + "class Base<T> {\npublic:\n  mut T kept;\n  Base(T kept) : kept(std::move(kept)) {}\n};\n"
        "class Derived<lifetime a> : public Base<std::vector<Seen<a>>> {\npublic:\n"
        "  Derived(std::vector<Seen<a>> all) : Base<std::vector<Seen<a>>>(std::move(all)) {}\n};",
        SEEN[1] + "struct Base<T> { kept: T }\nimpl<T> Base<T> { fn new(kept: T) -> Self { Base { kept } } }\n"
        "struct Derived<'a> { base: Base<Vec<Seen<'a>>> }\n"
        "impl<'a> Derived<'a> { fn new(all: Vec<Seen<'a>>) -> Self { Derived { base: Base::new(all) } } }"),
                ("int x = 1;\n  mut Derived<_> d{std::vector<Seen<_>>()};\n  d.kept.push_back(Seen<_>(x));\n"
                 "  int n = d.kept[0u64].to;",
                 "let x = 1;\n  let mut d = Derived::new(Vec::new());\n  d.base.kept.push(Seen { to: &x });\n"
                 "  let n = *d.base.kept[0].to;"),
                ("mut Derived<_> d{std::vector<Seen<_>>()};\n  { int x = 1; d.kept.push_back(Seen<_>(x)); }\n"
                 "  int n = d.kept[0u64].to;",
                 "let mut d = Derived::new(Vec::new());\n  { let x = 1; d.base.kept.push(Seen { to: &x }); }\n"
                 "  let n = *d.base.kept[0].to;")),
    initialized_base("parameter", (
        "class Base<lifetime a> {\npublic:\n  int&<a> kept;\n  Base(int&<a> kept) : kept(kept) {}\n};\n"
        "class Derived<lifetime a> : public Base<a> {\npublic:\n  Derived(int&<a> x) : Base<a>(x) {}\n};",
        "struct Base<'a> { kept: &'a i32 }\nimpl<'a> Base<'a> { fn new(kept: &'a i32) -> Self { Base { kept } } }\n"
        "struct Derived<'a> { base: Base<'a> }\n"
        "impl<'a> Derived<'a> { fn new(x: &'a i32) -> Self { Derived { base: Base::new(x) } } }"),
                ("int x = 1;\n  Derived<_> d{x};\n  int n = d.kept;",
                 "let x = 1;\n  let d = Derived::new(&x);\n  let n = *d.base.kept;"),
                ("mut int x = 1;\n  Derived<_> d{x};\n  x = 2;\n  int n = d.kept;",
                 "let mut x = 1;\n  let d = Derived::new(&x);\n  x = 2;\n  let n = *d.base.kept;")),
    initialized_base("two_lifetimes", (
        "class Base<lifetime a, lifetime b> {\npublic:\n  int&<a> x;\n  int&<b> y;\n"
        "  Base(int&<a> x, int&<b> y) : x(x), y(y) {}\n};\n"
        "class Derived<lifetime a, lifetime b> : public Base<b, a> {\npublic:\n"
        "  Derived(int&<a> p, int&<b> q) : Base<b, a>(q, p) {}\n};\n"
        "int&<a> first<lifetime a, lifetime b>(Derived<a, b>& d) { return d.y; }",
        "struct Base<'a, 'b> { x: &'a i32, y: &'b i32 }\n"
        "impl<'a, 'b> Base<'a, 'b> { fn new(x: &'a i32, y: &'b i32) -> Self { Base { x, y } } }\n"
        "struct Derived<'a, 'b> { base: Base<'b, 'a> }\n"
        "impl<'a, 'b> Derived<'a, 'b> {\n  fn new(p: &'a i32, q: &'b i32) -> Self { Derived { base: Base::new(q, p) } }\n}\n"
        "fn first<'a, 'b>(d: &Derived<'a, 'b>) -> &'a i32 { d.base.y }"),
                ("int x = 1;\n  mut int y = 2;\n  Derived<_, _> d{x, y};\n  int& r = first(d);\n  y = 3;\n  int n = r;",
                 "let x = 1;\n  let mut y = 2;\n  let d = Derived::new(&x, &y);\n  let r = first(&d);\n  y = 3;\n  let n = *r;"),
                ("mut int x = 1;\n  int y = 2;\n  Derived<_, _> d{x, y};\n  int& r = first(d);\n  x = 3;\n  int n = r;",
                 "let mut x = 1;\n  let y = 2;\n  let d = Derived::new(&x, &y);\n  let r = first(&d);\n  x = 3;\n  let n = *r;")),
    initialized_base("own_field", (
        "class Base<lifetime a> {\npublic:\n  int&<a> kept;\n  Base(int&<a> kept) : kept(kept) {}\n};\n"
        "class Derived<lifetime a> : public Base<a> {\npublic:\n  mut int own;\n  Derived(int&<a> x) : Base<a>(x), own(5) {}\n};",
        "struct Base<'a> { kept: &'a i32 }\nimpl<'a> Base<'a> { fn new(kept: &'a i32) -> Self { Base { kept } } }\n"
        "struct Derived<'a> { base: Base<'a>, own: i32 }\n"
        "impl<'a> Derived<'a> { fn new(x: &'a i32) -> Self { Derived { base: Base::new(x), own: 5 } } }"),
                ("int x = 1;\n  mut Derived<_> d{x};\n  d.own = 6;\n  int n = d.kept + d.own;",
                 "let x = 1;\n  let mut d = Derived::new(&x);\n  d.own = 6;\n  let n = *d.base.kept + d.own;"),
                ("int x = 1;\n  mut Derived<_> d{x};\n  int& r = d.own;\n  d.own = 6;\n  int n = d.kept + r;",
                 "let x = 1;\n  let mut d = Derived::new(&x);\n  let r = &d.own;\n  d.own = 6;\n  let n = *d.base.kept + *r;")),
) for route in pair)


def called_with_local(name: str, of: tuple[str, str], text: bool = False) -> tuple[Route, Route]:
    """A callable called with a borrow of a local. Its type takes any borrow, or in the wrong program only static ones."""
    def program(gti_lifetime: str, rust_lifetime: str) -> tuple[tuple[str, str], tuple[str, str]]:
        takes = ("std::string_view", f"&{rust_lifetime}str") if text else ("int&", f"&{rust_lifetime}i32")
        gti = takes[0] + gti_lifetime
        length = ("x.size() == 3u64 ? 1 : 2", "if x.len() == 3 { 1 } else { 2 }") if text else ("x", "*x")
        own = (('std::string own{"abc"};', "own.view()", 'let own = String::from("abc");') if text else
               ("int own = 1;", "own", "let own = 1;"))
        callable_ = of[0].format(gti), of[1].format(takes[1])
        made = "Box::new(use_it)" if callable_[1].startswith("Box") else "use_it"
        return ((f"int use({gti} x) {{ return {length[0]}; }}", f"fn use_it(x: {takes[1]}) -> i32 {{ {length[1]} }}"),
                (f"{callable_[0]} call{{use}};\n  {own[0]}\n  int n = call({own[1]});",
                 f"let call: {callable_[1]} = {made};\n  {own[2]}\n  let n = call(&own);"))

    good, wrong = program("", ""), program("<static>", "'static ")
    return initialized_base(name, good[0], good[1], wrong[1], "static_input", changed=wrong[0])


STATIC_INPUTS = tuple(route for pair in (
    called_with_local("function_ptr", ("std::function_ptr<int({})>", "fn({}) -> i32")),
    called_with_local("function", ("std::function<int({})>", "Box<dyn Fn({}) -> i32>")),
    called_with_local("function_ptr_text", ("std::function_ptr<int({})>", "fn({}) -> i32"), text=True),
) for route in pair)


INHERITANCE = Group(
    "A base class is a field of the derived struct, and a base reference is a reference to "
    "that field. An interface is a trait, a call through it a call on `dyn Trait`. A written "
    "lifetime parameter of an interface is one of the trait.", (
        Shape("base_field", (
            derived("inherited_method", store=("d.put($M($O;_));", "d.base.put($M($O;_));")),
            derived("own_method", store=("d.put_here($M($O;_));", "d.put_here($M($O;_));")),
            derived("base_reference",
                    ("void fill<lifetime a>(mut Base<a>& b, mut $H(a) x) { b.put(std::move(x)); }",
                     "fn fill<'a>(b: &mut Base<'a>, x: $H(a)) { b.put(x); }"),
                    ("fill(d, $M($O;_));", "fill(&mut d.base, $M($O;_));")),
            derived("read_through_base",
                    ("int look<lifetime a>(Base<a>& b) { return b.get(); }",
                     "fn look<'a>(b: &Base<'a>) -> i32 { b.get() }"),
                    ("d.put($M($O;_)); [[discard]] look(d);",
                     "d.base.put($M($O;_)); look(&d.base);")),
            # An enum that holds a reference cannot be assigned to a field (#1431).
            unwritten_constructor(holders=("class", "nested", "list")),
            unwritten_constructor("unwritten_constructor_leaf", LEAF_BASE, "x",
                                  holders=("class", "nested", "list"))),
              approximate="a base class is a field in Rust"),
        # A receiver through a reference to the base cannot be written: `std::move` takes no
        # reference (GTI-S2018).
        Shape("consumed", tuple(
            consumed(method, destructor, stored, receiver) for method in ("base", "derived")
            for destructor in ("none", "base", "derived", "field") for stored in ("mut", "read")
            for receiver in ("temporary", "moved")),
              approximate="the method that Rust's Loud has for itself is inherited in GTI"),
        # An interface is a trait and a call through it one on `dyn Trait`: nothing differs.
        Shape("virtual_store", (
            sinks("direct", store=("l.put($O);", "l.put($O);")),
            sinks("through_interface", SEND, ("send(l, $O);", "send(&mut l, $O);")),
            sinks("local_through_interface", SEND,
                  ("{ $L send(l, $l); }", "{ $L send(&mut l, $l); }"), never=True, inner=True)),
              also=("int/class/virtual_store.local_through_interface/loop/none/whole",)),
        Shape("override_keeps", (
            sinks("as_declared", SEND, ("send(l, $O);", "send(&mut l, $O);")),
            overrides("undeclared", "$E", "@E", "_"),
            overrides("demands_more", "$P", "$P", "a"))),
        Shape("override_returns", (
            picks_through("receiver", "this.own", "self.own"),
            picks_through("parameter", "hint", "hint", never=True, unrelated=True))),
        Shape("selected_reference", SELECTED_REFERENCES),
        Shape("static_input", STATIC_INPUTS),
        Shape("base_initializer", BASE_INITIALIZERS, approximate="a base class is a field in Rust"),
        PROMISES,
    ))


# `mut` borrows ---------------------------------------------------------------------

SLOT = ("class Slot<lifetime a> {\npublic:\n  $X to;\n  Slot($X to) : to(to) {}\n"
        "  void put() mut { $S(this.to) }\n};\n",
        "struct Slot<'a> { to: $X }\nimpl<'a> Slot<'a> { fn put(&mut self) { $S(self.to) } }\n")


def exclusive(name: str, functions=NONE, before=NONE, store=("", ""), read=("", ""),
              **options) -> Route:
    return variant(name, functions, before, T(*store), T(*read), holders=ONE, exclusive=True,
                   **options)


MUT_BORROWS = Group(
    "A `mut T&` is a `&mut T`. Passing or storing one reborrows it, as in Rust.", (
        Shape("mut_reference", (
            exclusive("local", store=("$Z r = $W;", "let r = $W;"), read=("$D(r)", "$D(r)"),
                      repeatable=False),
            exclusive("reborrow", store=("$Z r = $W;\n  $Z s = r;", "let r = $W;\n  let s = &mut *r;"),
                      read=("$D(s)", "$D(s)"), repeatable=False),
            exclusive("returned", T("$X same<lifetime a>($X x) { return x; }",
                                    "fn same<'a>(x: $X) -> $X { x }"),
                      store=("$Z r = same($W);", "let r = same($W);"), read=("$D(r)", "$D(r)"),
                      repeatable=False),
            exclusive("shared_again", T("$P look<lifetime a>($X x) { return $T(x); }",
                                        "fn look<'a>(x: $X) -> $P { $T(x) }"),
                      store=("$E r = look($W);", "let r = look($W);"), read=("$R(r)", "$R(r)"),
                      repeatable=False))),
        Shape("mut_in_object", (
            exclusive("local", T(*SLOT), store=("mut Slot<_> s{$W};", "let mut s = Slot { to: $W };"),
                      read=("$D(s.to)", "$D(s.to)"), repeatable=False),
            exclusive("written", T(*SLOT),
                      store=("mut Slot<_> s{$W};\n  s.put();",
                             "let mut s = Slot { to: $W };\n  s.put();"),
                      read=("$D(s.to)", "$D(s.to)"), repeatable=False),
            exclusive("in_vector", T(*SLOT), vector("Slot<_>"),
                      ("out.push_back(Slot<_>($W));", "out.push(Slot { to: $W });"),
                      ("$D(out[0u64].to)", "$D(out[0].to)")),
            exclusive("through_function",
                      T(SLOT[0] + "void keep<lifetime a>(mut std::vector<Slot<a>>& to, $X x) "
                        "{ to.push_back(Slot<a>(x)); }",
                        SLOT[1] + "fn keep<'a>(to: &mut Vec<Slot<'a>>, x: $X) "
                        "{ to.push(Slot { to: x }); }"),
                      vector("Slot<_>"), ("keep(out, $W);", "keep(&mut out, $W);"),
                      ("$D(out[0u64].to)", "$D(out[0].to)")))),
        Shape("two_phase", (
            # The argument reads the list that the call changes.
            variant("own_size", NONE, vector("$H(_)"),
                    T("out.push_back($M($O;_)); out.reserve(out.size() + 1u64);",
                      "out.push($M($O;_)); out.reserve(out.len() + 1);"),
                    FIRST, OUT),
            variant("own_element", NONE, vector("$H(_)"),
                    T("out.push_back($M($O;_)); out.push_back(out[0u64]);",
                      "out.push($M($O;_)); out.push(out[0].clone());"),
                    FIRST, OUT, holders=COPYABLE),
            # The argument is the last use of a borrow of the receiver, or not.
            *(variant(name, T(
                "class Count {\n  mut int n;\npublic:\n  Count(int n) : n(n) {}\n"
                "  void add(int by) mut { this.n = this.n + by; }\n  int& look() { return this.n; }\n};",
                "struct Count { n: i32 }\nimpl Count {\n  fn add(&mut self, by: i32) { self.n += by; }\n"
                "  fn look(&self) -> &i32 { &self.n }\n}"), NONE,
                T("mut Count count{0};\n  int& seen_now = count.look();\n  count.add(seen_now);",
                  "let mut count = Count { n: 0 };\n  let seen_now = count.look();\n  count.add(*seen_now);"),
                Pair(*read), None, repeatable=False, owners=("int",), holders=ONE, inner=True,
                never=never, twin="two_phase.last_use" if never else "")
              for name, read, never in (
                  ("last_use", ("count.look() + 1", "*count.look() + 1"), False),
                  ("used_after", ("seen_now + 1", "*seen_now + 1"), True))))),
    ))

# A borrow of an object's own storage, stored by a function that has a reference to it ------

def own_part(source: str):
    """The borrowed leaf of `p`, an object of the model's kind `Own`."""
    def leaf(c: Context) -> Pair:
        place = {"field": "p.n", "nested": "p.inner.n",
                 "method": "p.part()", "helper": "own_of(p)",
                 "link": "p.link"}[source]
        made = source in ("method", "helper", "link")
        rust = place if made else f"&{place}"
        if c.leaf is TEXT:
            return Pair(place if made else f"{place}.view()", rust)
        return Pair(place if c.leaf is INT else f"raw_leaf(&{place})", rust)
    return leaf


# The lifetime that the signature gives the stored borrow. That of the destination is `a`.
LIFETIMES = {"unwritten": "", "shared": "a", "bounded": "b", "unrelated": "b"}


def own_storage(lifetimes: str, destination: str, source: str) -> Route:
    region, bound = LIFETIMES[lifetimes], lifetimes == "bounded"
    # `link` is what the object borrows, so the stored borrow has the lifetime in the
    # object's type. The other sources are storage of the object: that of the reference.
    link = source in ("link", "accessor_link")
    names = ["a", *(["b"] if region == "b" else []), *(["h"] if region and not link else [])]
    binders = f"<{', '.join(f'lifetime {name}' for name in names)}>" if region else ""
    rust_binders = f"<{', '.join(chr(39) + name for name in names)}>"
    outlives = " where 'b: 'a" if bound else ""
    parameter = Pair("Own& p", "p: &Own<'a>" if link else "p: &'a Own<'_>") if not region else (
        Pair(f"Own<{region}>& p", f"p: &Own<'{region}>") if link else
        Pair(f"Own<h>&<{region}> p", f"p: &'{region} Own<'h>"))

    def functions(c: Context) -> Pair:
        holder = c.type("a") if region else c.elided_type()
        made = Pair("p.peek()", "p.peek()") if source.startswith("accessor") else \
            c.make(own_part(source)(c), "a" if region else "_")
        out = Pair(holder.gti, c.type("a").rust)
        if destination != "assign":
            out = Pair(f"std::vector<{out.gti}>", f"Vec<{out.rust}>")
        body = {"push": Pair(f"out.push_back({made.gti});", f"out.push({made.rust});"),
                "assign": Pair(f"out = {made.gti};", f"*out = {made.rust};"),
                "local": Pair(f"mut {c.type('a' if region else '_').gti} t = {made.gti}; "
                              "out.push_back(std::move(t));",
                              f"let t = {made.rust}; out.push(t);")}[destination]
        helper = Pair("", "")
        if source == "helper":
            helper = Pair("std::string_view own_of(Own& p) { return p.n.view(); }\n",
                          "fn own_of<'a>(p: &'a Own<'_>) -> &'a str { &p.n }\n")
            if c.leaf is not TEXT:
                helper = Pair("int& own_of(Own& p) { return p.n; }\n",
                              "fn own_of<'a>(p: &'a Own<'_>) -> &'a i32 { &p.n }\n")
        return Pair(
            f"{helper.gti}void keep{binders}(mut {out.gti}& out, {parameter.gti})"
            f"{' requires outlives<b, a>' if bound else ''} {{ {body.gti} }}",
            f"{helper.rust}fn keep{rust_binders}(out: &mut {out.rust}, {parameter.rust})"
            f"{outlives} {{ {body.rust} }}")

    def methods(c: Context) -> Pair:
        """An accessor that returns a holder by value: of the object, or of what it holds."""
        if not source.startswith("accessor"):
            return Pair("", "")
        name = "a" if link else "_"
        place = "link" if link else "n"
        borrow = Pair("this.n.view()" if c.leaf is TEXT and not link else f"this.{place}",
                      f"self.{place}" if link else "&self.n")
        if c.leaf not in (INT, TEXT):
            borrow = Pair(f"raw_leaf(&this.{place})", "")
        made = c.make(borrow, name)
        return Pair(f"  {c.type(name).gti} peek() {{ return {made.gti}; }}\n",
                    f"  fn peek(&self) -> {c.type(name).rust} {{ {made.rust} }}\n")

    assign = destination == "assign"
    never = lifetimes == "unrelated"
    return Route(
        f"{destination}_{source}", functions,
        T("mut $H(_) c = $M($V;_);", "let mut c = $M($V;_);") if assign else vector("$H(_)"),
        T("keep(c, o);", "keep(&mut c, &o);") if assign
        else T("keep(out, o);", "keep(&mut out, &o);"),
        Pair("read(c)", "read(&c)") if assign else FIRST, assigns=assign,
        second="replaces" if assign else "", part="inner" if source == "nested" else "",
        whole=UNUSED if assign else OUT, owners=("object", "text_object"),
        holders=("class", "nested", "enum"), never=never, unrelated=never, required=not never,
        raw=f"own_unwritten.{destination}_{source}", methods=methods)


OWN_STORAGE = Group(
    "A function has a `mut` reference to a destination and a reference `p` to an object, and "
    "stores a borrow of a part of `*p` in the destination, or (`link`) a copy of the borrow "
    "that the object holds. An `accessor` returns the new holder by value instead. The "
    "object ends, or what it holds changes, never both. "
    "GTI infers the relation if no "
    "lifetime is written; the Rust function writes it.",
    tuple(Shape(f"own_{lifetimes}", tuple(
        own_storage(lifetimes, destination, source) for destination in ("push", "assign", "local")
        for source in ("field", "method", "helper", "nested", "link", "accessor",
                       "accessor_link"))) for lifetimes in LIFETIMES))

# Generics --------------------------------------------------------------------------

CELL = ("class Cell<T> {\n  mut T item;\npublic:\n  Cell(mut T item) : item(std::move(item)) {}\n"
        "  void set(mut T next) mut { this.item = std::move(next); }\n"
        "  T& peek() { return this.item; }\n};\n",
        "struct Cell<T> { item: T }\nimpl<T> Cell<T> {\n  fn new(item: T) -> Self { Cell { item } }\n"
        "  fn set(&mut self, next: T) { self.item = next; }\n"
        "  fn peek(&self) -> &T { &self.item }\n}\n")
# `get` copies, so not every holder can have it.
COPIES = ("class Cell<T> {\n  mut T item;\npublic:\n  Cell(T item) : item(item) {}\n"
          "  void set(T next) mut { this.item = next; }\n  T get() { return this.item; }\n"
          "  T& peek() { return this.item; }\n};\n",
          "struct Cell<T> { item: T }\nimpl<T: Copy> Cell<T> {\n"
          "  fn new(item: T) -> Self { Cell { item } }\n"
          "  fn set(&mut self, next: T) { self.item = next; }\n"
          "  fn get(&self) -> T { self.item }\n  fn peek(&self) -> &T { &self.item }\n}\n")
BAG = ("class Bag<std::vector_element T> {\n  mut std::vector<T> items{};\npublic:\n  Bag() = default;\n"
       "  void add(mut T next) mut { this.items.push_back(std::move(next)); }\n"
       "  uint64_t size() { return this.items.size(); }\n"
       "  T& first() { return this.items[0u64]; }\n};\n",
       "struct Bag<T> { items: Vec<T> }\nimpl<T> Bag<T> {\n"
       "  fn new() -> Self { Bag { items: Vec::new() } }\n"
       "  fn add(&mut self, next: T) { self.items.push(next); }\n"
       "  fn size(&self) -> usize { self.items.len() }\n  fn first(&self) -> &T { &self.items[0] }\n}\n")
DUO = ("class Duo<T, U> {\npublic:\n  T left;\n  U right;\n"
       "  Duo(T left, U right) : left(left), right(right) {}\n  T one() { return this.left; }\n};\n",
       "#[derive(Clone, Copy)]\nstruct Duo<T, U> { left: T, right: U }\n"
       "impl<T: Copy, U: Copy> Duo<T, U> { fn one(&self) -> T { self.left } }\n")
OPTION = ("enum class Opt<T> { none, some(T value) };\n"
          "int look(Opt<$H(e)>& c) {\n  switch (c) {\n    case Opt<$H(e)>::none: return 9;\n"
          "    case Opt<$H(e)>::some(auto& value): return read(value);\n  }\n}\n",
          "enum Opt<T> { None, Some(T) }\nfn look(c: &Opt<$H(_)>) -> i32 "
          "{ match c { Opt::None => 9, Opt::Some(value) => read(value) } }\n")


def bags(name: str, extra=("", ""), store=("", ""), **options) -> Route:
    return variant(name, T(BAG[0] + extra[0], BAG[1] + extra[1]),
                   T("mut Bag<$H(_)> out{};", "let mut out = Bag::new();"), T(*store),
                   Pair("read(out.first())", "read(out.first())"),
                   Pair("(out.size() > 0u64 ? 1 : 2)", "if out.size() > 0 { 1 } else { 2 }"),
                   **options)


def crossed(name: str, gti: str, rust: str, **options) -> Route:
    """One box is filled from another, which always ends at once; only its content counts."""
    return variant(name, T(COPIES[0] + gti, COPIES[1] + rust),
                   T("mut Cell<$H(_)> c = Cell<$H(_)>($M($V;_));", "let mut c = Cell::new($M($V;_));"),
                   T("{ mut Cell<$H(_)> from = Cell<$H(_)>($M($O;_)); mix(c, from); }",
                     "{ let mut from = Cell::new($M($O;_)); mix(&mut c, &mut from); }"),
                   Pair("read(c.peek())", "read(c.peek())"), second="replaces", assigns=True,
                   holders=("class", "nested"), **options)


def picks(name: str, store: tuple[str, str], extra=("", "")) -> Route:
    """Of two borrows only that of `o` is kept, so `p` is free again after the store."""
    return variant(name, T(DUO[0] + extra[0], DUO[1] + extra[1]), vector("$H(_)"), T(*store), FIRST, OUT,
                   second="keeps", holders=COPYABLE)


MADE = "Duo<$H(_), $H(_)>($M($O;_), $M($V;_))", "Duo { left: $M($O;_), right: $M($V;_) }"

GENERICS = Group(
    "A type parameter is a type parameter; `std::vector_element` has no Rust counterpart. What "
    "a type parameter holds is in the type at each use, in both languages. An unwritten "
    "lifetime in a type argument is inferred from the store; Rust writes it.", (
        Shape("user_container", (
            variant("set", T(*CELL), T("mut Cell<$H(_)> c = Cell<$H(_)>($M($V;_));",
                                       "let mut c = Cell::new($M($V;_));"),
                    T("c.set($M($O;_));", "c.set($M($O;_));"),
                    Pair("read(c.peek())", "read(c.peek())"), second="replaces", assigns=True),
            bags("add", store=("out.add($M($O;_));", "out.add($M($O;_));")),
            bags("function", ("void put<std::vector_element T>(mut Bag<T>& bag, mut T next) "
                              "{ bag.add(std::move(next)); }",
                              "fn put<T>(bag: &mut Bag<T>, next: T) { bag.add(next); }"),
                 ("put(out, $M($O;_));", "put(&mut out, $M($O;_));")),
            bags("generic_method",
                 ("class Tool {\npublic:\n  Tool() = default;\n"
                  "  void put<std::vector_element T>(mut Bag<T>& bag, mut T next) "
                  "{ bag.add(std::move(next)); }\n};",
                  "struct Tool {}\nimpl Tool { fn put<T>(&self, bag: &mut Bag<T>, next: T) "
                  "{ bag.add(next); } }"),
                 ("Tool tool{}; tool.put(out, $M($O;_));",
                  "let tool = Tool {}; tool.put(&mut out, $M($O;_));")),
            bags("local", ("void put<std::vector_element T>(mut Bag<T>& bag, mut T next) "
                           "{ bag.add(std::move(next)); }",
                           "fn put<T>(bag: &mut Bag<T>, next: T) { bag.add(next); }"),
                 ("{ $L put(out, $M($l;_)); }", "{ $L put(&mut out, $M($l;_)); }"),
                 never=True, inner=True))),
        Shape("between_boxes", (
            crossed("unwritten", "void mix(mut Cell<$H(e)>& to, mut Cell<$H(e)>& from) "
                    "{ to.set(from.get()); }",
                    "fn mix<'a>(to: &mut Cell<$H(a)>, from: &mut Cell<$H(a)>) { to.set(from.get()); }"),
            crossed("shared", "void mix<lifetime a>(mut Cell<$H(a)>& to, mut Cell<$H(a)>& from) "
                    "{ to.set(from.get()); }",
                    "fn mix<'a>(to: &mut Cell<$H(a)>, from: &mut Cell<$H(a)>) { to.set(from.get()); }"),
            crossed("bounded", "void mix<lifetime a, lifetime b>(mut Cell<$H(a)>& to, "
                    "mut Cell<$H(b)>& from) requires outlives<b, a> { to.set(from.get()); }",
                    "fn mix<'a, 'b: 'a>(to: &mut Cell<$H(a)>, from: &mut Cell<$H(b)>) "
                    "{ to.set(from.get()); }"),
            crossed("type_parameter", "void mix<T>(mut Cell<T>& to, mut Cell<T>& from) "
                    "{ to.set(from.get()); }",
                    "fn mix<T: Copy>(to: &mut Cell<T>, from: &mut Cell<T>) { to.set(from.get()); }"),
            crossed("unrelated", "void mix<lifetime a, lifetime b>(mut Cell<$H(a)>& to, "
                    "mut Cell<$H(b)>& from) { to.set(from.get()); }",
                    "fn mix<'a, 'b>(to: &mut Cell<$H(a)>, from: &mut Cell<$H(b)>) "
                    "{ to.set(from.get()); }", never=True, unrelated=True))),
        Shape("one_of_two", (
            picks("method", (f"{{ Duo<$H(_), $H(_)> d = {MADE[0]}; out.push_back(d.one()); }}",
                             f"{{ let d = {MADE[1]}; out.push(d.one()); }}")),
            picks("function", (f"out.push_back(one_of({MADE[0]}));", f"out.push(one_of({MADE[1]}));"),
                  ("T one_of<T, U>(Duo<T, U> d) { return d.left; }",
                   "fn one_of<T, U>(d: Duo<T, U>) -> T { d.left }")),
            picks("turned", (f"{{ Duo<$H(_), $H(_)> d = turn({MADE[0]}); out.push_back(d.right); }}",
                             f"{{ let d = turn({MADE[1]}); out.push(d.right); }}"),
                  ("Duo<U, T> turn<T, U>(Duo<T, U> d) { return Duo<U, T>(d.right, d.left); }",
                   "fn turn<T, U>(d: Duo<T, U>) -> Duo<U, T> { Duo { left: d.right, right: d.left } }")))),
        Shape("generic_destructor", tuple(
            variant(name, T("class Keeper<T> {\npublic:\n  mut T item;\n  mut int seen = 0;\n"
                            "  Keeper(mut T item) : item(std::move(item)) {}\n"
                            + ("  ~Keeper() { this.seen = 1; }\n" if drops else "") + "};",
                            "struct Keeper<T> { item: T, seen: i32 }\n"
                            "impl<T> Keeper<T> { fn new(item: T) -> Self { Keeper { item, seen: 0 } } }"
                            + ("\nimpl<T> Drop for Keeper<T> { fn drop(&mut self) { self.seen = 1; } }"
                               if drops else "")),
                    vector("Keeper<$H(_)>"),
                    T("out.push_back(Keeper<$H(_)>($M($O;_)));", "out.push(Keeper::new($M($O;_)));"),
                    Pair("read(out[0u64].item)", "read(&out[0].item)"))
            for name, drops in (("drops", True), ("plain", False)))),
        Shape("generic_payload", (
            variant("direct", T(*OPTION), vector("Opt<$H(_)>"),
                    T("out.push_back(Opt<$H(_)>::some($M($O;_)));", "out.push(Opt::Some($M($O;_)));"),
                    Pair("look(out[0u64])", "look(&out[0])"), OUT, holders=COPYABLE),
            variant("wrapped", T(OPTION[0] + "Opt<T> wrap<T>(T value) { return Opt<T>::some(value); }",
                                 OPTION[1] + "fn wrap<T>(value: T) -> Opt<T> { Opt::Some(value) }"),
                    vector("Opt<$H(_)>"),
                    T("out.push_back(wrap($M($O;_)));", "out.push(wrap($M($O;_)));"),
                    Pair("look(out[0u64])", "look(&out[0])"), OUT, holders=COPYABLE))),
    ))

# Results of methods ------------------------------------------------------------------

def result_method(name: str, method: str, rust: str, call: tuple[str, str], **options) -> Route:
    """`@R` is the borrowed leaf of the receiver; `$q` is the lifetime `q` in the type."""
    def methods(c: Context) -> Pair:
        own = Pair("this.n.view()", "self.n.as_str()") if c.leaf is TEXT else Pair("this.n", "&self.n")
        if c.leaf not in (INT, TEXT):
            own = Pair("raw_leaf(&this.n)", "")
        kinds = (c.leaf.param.gti.replace("<a>", "<q>"), c.leaf.param.rust.replace("'a", "'q"))
        plain = c.leaf.param.rust.replace("'a ", "")
        return Pair(_expand(method.replace("$q", kinds[0]), c, 0).replace("@R", own.gti),
                    rust.replace("$q", kinds[1]).replace("$E", plain).replace("@R", own.rust))
    return variant(name, NONE, vector("$H(_)"), T(*call), FIRST, OUT, methods=methods,
                   owners=("object", "text_object"), holders=("class", "nested", "enum"), **options)


def held_or_own(way: str, part: str) -> Route:
    """A result that is of what the object holds, or of the object's own storage.

    The first may outlive the object. `own_as_held` returns the second and says the first.
    """
    held = part == "held"

    def value(c: Context, place: str) -> Pair:
        if held:
            own = Pair(f"{place}.link", f"{place}.link")
        else:
            own = (Pair(f"{place}.n.view()", f"{place}.n.as_str()") if c.leaf is TEXT
                   else Pair(f"{place}.n", f"&{place}.n"))
        if c.leaf not in (INT, TEXT):
            own = Pair(f"raw_leaf(&{own.gti})", "")
        return Pair(own.gti, own.rust.replace("this.", "self."))

    def function(c: Context) -> Pair:
        if way != "parameter":
            return Pair("", "")
        made = value(c, "h")
        signature = ("$P part_of<lifetime a>(Own<a>& h)", "fn part_of<'a>(h: &Own<'a>) -> $P")
        if part == "own":
            signature = ("$P part_of<lifetime a, lifetime h>(Own<h>&<a> h)",
                         "fn part_of<'a, 'h>(h: &'a Own<'h>) -> $P")
        return T(f"{signature[0]} {{ return {made.gti}; }}", f"{signature[1]} {{ {made.rust} }}")(c)

    def methods(c: Context) -> Pair:
        if way != "receiver":
            return Pair("", "")
        made, plain = value(c, "this"), c.leaf.param.rust.replace("'a ", "")
        kind = Pair("$E", plain) if part == "own" else Pair("$P", "$P")
        text = T(f"{kind.gti} part_of() {{ return {made.gti}; }}",
                 f"fn part_of(&self) -> {kind.rust} {{ {made.rust} }}")(c)
        return Pair(f"  {text.gti}\n", f"  {text.rust}\n")

    call = ("part_of(o)", "part_of(&o)") if way == "parameter" else ("o.part_of()", "o.part_of()")
    wrong = part == "own_as_held"
    return variant(f"{way}_{part}", function, vector("$H(_)"),
                   T(f"out.push_back($M({call[0]};_));", f"out.push($M({call[1]};_));"), FIRST, OUT,
                   methods=methods, owners=("object", "text_object"),
                   holders=("class", "nested", "enum"), never=wrong, unrelated=wrong)


RESULTS = Group(
    "An unwritten borrow in the result of a method is of the receiver (RFC 0021, LC-6), as in "
    "Rust. A written lifetime says that it is of the parameter.", (
        Shape("method_result", (
            result_method("receiver", "  $E name($E hint) { return @R; }\n",
                          "  fn name(&self, _hint: $E) -> $E { @R }\n",
                          ("out.push_back($M(o.name($V);_));", "out.push($M(o.name($V);_));"),
                          second="keeps"),
            result_method("parameter", "  $q name<lifetime q>($q hint) { return hint; }\n",
                          "  fn name<'q>(&self, hint: $q) -> $q { hint }\n",
                          ("out.push_back($M(p.name($O);_));", "out.push($M(p.name($O);_));"),
                          second="keeps"),
            result_method("parameter_unwritten", "  $E name($E hint) { return hint; }\n",
                          "  fn name(&self, hint: $E) -> $E { hint }\n",
                          ("out.push_back($M(p.name($O);_));", "out.push($M(p.name($O);_));"),
                          second="keeps", never=True, unrelated=True))),
        Shape("held_or_own", tuple(held_or_own(way, part) for way in ("parameter", "receiver")
                                   for part in ("held", "own", "own_as_held"))),
    ))

# Types that hide a borrow --------------------------------------------------------------

WORDS = ("struct Words {\n  mut int64_t first = 0; mut int64_t second = 0;\n"
         "  mut int64_t third = 0; mut int64_t fourth = 0;\n  Words() = default;\n};\n")
PLACE = "std::typed_address<T>(std::erase_address(this.bytes.data()))"


def _bytes(name: str, shown: bool) -> tuple[str, str]:
    """An owner of 32 bytes in which one value is made. `shown` puts its type in the owner's."""
    of, each = ("<std::layout_queryable T>", "") if shown else ("", "<std::layout_queryable T>")
    kind, bound, marker = ("<T>", "", "T") if shown else ("", "<T: 'static>", "()")
    return (WORDS + f"class {name}{of} {{\n  mut std::uninitialized<Words> bytes{{}};\npublic:\n"
            f"  {name}() {{}}\n"
            f"  void put{each}(T value) mut {{ unsafe {{ std::construct_owned_at({PLACE}, this, value); }} }}\n"
            f"  void move_in{each}(mut T value) mut requires std::move_constructible<T> {{\n"
            f"    unsafe {{ std::initialize_owned_at({PLACE}, this, std::move(value)); }}\n  }}\n"
            f"  T& get{each}() {{ unsafe {{ return std::assume_ref({PLACE}, this); }} }}\n"
            "  int size() { return 1; }\n};\n",
            f"struct {name}{kind} {{ bytes: std::mem::MaybeUninit<[u64; 4]>, "
            f"marker: std::marker::PhantomData<{marker}> }}\nimpl{kind} {name}{kind} {{\n"
            f"  fn new() -> Self {{ {name} {{ bytes: std::mem::MaybeUninit::uninit(), "
            "marker: std::marker::PhantomData } }\n"
            f"  fn put{bound}(&mut self, value: T) {{ unsafe {{ (self.bytes.as_mut_ptr() as *mut T)"
            ".write(value) } }\n"
            f"  fn move_in{bound}(&mut self, value: T) {{ self.put(value) }}\n"
            f"  fn get{bound}(&self) -> &T {{ unsafe {{ &*(self.bytes.as_ptr() as *const T) }} }}\n"
            "  fn size(&self) -> i32 { 1 }\n}\n")


SHOWN, HIDDEN = _bytes("RawCell", True), _bytes("Bytes", False)
SIZE = Pair("s.size()", "s.size()")
# Only the number is kept, so nothing that happens to the owner later can be wrong.
NUMBER = ("$H(_) c = $M($O;_);\n  int number = read(c);\n  ",
          "let c = $M($O;_);\n  let number = read(&c);\n  ")


def raw_cell(name: str, store: tuple[str, str], extra=("", "")) -> Route:
    return variant(name, T(SHOWN[0] + extra[0], SHOWN[1] + extra[1]),
                   T("mut RawCell<$H(_)> s{};", "let mut s = RawCell::<$H(_)>::new();"), T(*store),
                   Pair("read(s.get())", "read(s.get())"), SIZE, holders=COPYABLE,
                   imports=("std.memory",))


def raw_bytes(name: str, method: str, value: bool = False) -> Route:
    """`value` keeps the number that the borrow refers to, which borrows nothing."""
    stored = ("number", "number") if value else ("$M($O;_)", "$M($O;_)")
    first = NUMBER if value else ("", "")
    read = (lambda c: Pair("s.get<int>()", "*s.get::<i32>()")) if value else \
        T("read(s.get<$H(_)>())", "read(s.get::<$H(_)>())")
    return variant(name, T(*HIDDEN), T("mut Bytes s{};", "let mut s = Bytes::new();"),
                   T(f"{first[0]}s.{method}({stored[0]});", f"{first[1]}s.{method}({stored[1]});"),
                   read, SIZE,
                   holders=COPYABLE, imports=("std.memory",), never=not value, static=not value)


def looks(name: str, kind: str) -> Route:
    """An owner of an object behind an interface. `kind` is what the interface shows."""
    shown, value = kind == "shown", kind == "value"
    a, held = "<a>" if shown else "", ("int", "i32") if value else ("$H(a)", "$H(a)")
    owned = ("" if value else "<lifetime a>", "" if value else "<'a>")
    trait = "<'a>" if shown else ""
    body = ("this.seen", "self.seen") if value else ("read(this.seen)", "read(&self.seen)")
    functions = T(
        f"interface Look{'<lifetime a>' if shown else ''} {{ int look(); }};\n"
        f"class Plain{owned[0]} : public Look{a} {{\n  {held[0]} seen;\npublic:\n"
        f"  Plain({held[0]} seen) : seen(seen) {{}}\n"
        f"  int look() override {{ return {body[0]}; }}\n}};",
        f"trait Look{trait} {{ fn look(&self) -> i32; }}\n"
        f"struct Plain{owned[1]} {{ seen: {held[1]} }}\n"
        f"impl{owned[1]} Look{trait} for Plain{owned[1]} {{ fn look(&self) -> i32 {{ {body[1]} }} }}")
    of = "" if value else "<_>"
    made = ("number", "number") if value else ("$M($O;_)", "$M($O;_)")
    first = NUMBER if value else ("", "")
    options = {"holders": COPYABLE, "never": kind == "hidden", "static": kind == "hidden"}
    if name.startswith("inline"):
        return variant(name, functions, T("mut std::inline_polymorphic<Look, 32, 8> out{};",
                                          "let mut out: Option<Box<dyn Look + 'static>> = None;"),
                       T(f"{first[0]}out.replace(Plain{of}({made[0]}));",
                         f"{first[1]}out = Some(Box::new(Plain {{ seen: {made[1]} }}));"),
                       Pair("out.get().look()", "out.as_ref().unwrap().look()"),
                       Pair("(out.has_value() ? 1 : 2)", "if out.is_some() { 1 } else { 2 }"),
                       imports=("std.polymorphic",), **options)
    look = "Look<_>" if shown else "Look"
    kept = "Box<dyn Look<'_> + '_>" if shown else "Box<dyn Look + 'static>"
    return variant(name, functions, T(f"mut std::vector<std::unique_ptr<{look}>> out{{}};",
                                      f"let mut out: Vec<{kept}> = Vec::new();"),
                   T(f"{first[0]}out.push_back(std::upcast_unique<{look}, Plain{of}>("
                     f"std::make_unique<Plain{of}>({made[0]})));",
                     f"{first[1]}out.push(Box::new(Plain {{ seen: {made[1]} }}));"),
                   Pair("out[0u64]->look()", "out[0].look()"), OUT, imports=("std.memory",), **options)


READER = ("class Reader<lifetime a> {\n  $H(a) seen;\npublic:\n  Reader($H(a) seen) : seen(seen) {}\n"
          "  int operator()() { return read(this.seen); }\n};\n",
          "struct Reader<'a> { seen: $H(a) }\n"
          "impl<'a> Reader<'a> { fn call(&self) -> i32 { read(&self.seen) } }\n")
# `T: 'a` is what `T&<a>` promises in GTI.
ANY = ("class AnyRef<lifetime a> {\n  std::erased_object&<a> object;\npublic:\n"
       "  AnyRef<T>(T&<a> object) : object(std::erase_ref(object)) {}\n"
       "  unsafe T& get<T>() { unsafe { return std::restore_ref<T>(this.object); } }\n};\n"
       "int look(AnyRef<_>& any) { unsafe { return read(any.get<$H(_)>()); } }\n",
       "struct AnyRef<'a> { object: *const (), marker: std::marker::PhantomData<&'a ()> }\n"
       "impl<'a> AnyRef<'a> {\n  fn new<T: 'a>(object: &'a T) -> Self {\n"
       "    AnyRef { object: object as *const T as *const (), marker: std::marker::PhantomData }\n  }\n"
       "  unsafe fn get<T>(&self) -> &'a T { &*(self.object as *const T) }\n}\n"
       "fn look(any: &AnyRef<'_>) -> i32 { unsafe { read(any.get::<$H(_)>()) } }\n")


def handle(name: str, copied: bool = False, hidden: bool = False) -> Route:
    """What keeps the borrow is `c`. The handle has only its address, without a type."""
    region = "_" if hidden else "a"
    generic = ("", "") if hidden else ("<lifetime a>", "<'a>")
    kept = "static" if hidden else "a"
    marker = "()" if hidden else "*mut $H(a)"
    functions = T(
        f"class Handle{generic[0]} {{\n  void* address = nullptr;\npublic:\n"
        f"  Handle(mut $H({region})& target) : address(std::erase_address(&target)) {{}}\n"
        f"  void put($H({region}) value) {{\n"
        f"    unsafe {{ *std::typed_address<$H({region})>(this.address) = value; }}\n  }}\n}};",
        "#[derive(Clone, Copy)]\n"
        f"struct Handle{generic[1]} {{ address: *mut (), marker: std::marker::PhantomData<{marker}> }}\n"
        f"impl{generic[1]} Handle{generic[1]} {{\n"
        f"  fn new(target: &mut $H({region})) -> Self {{\n"
        "    Handle { address: target as *mut _ as *mut (), marker: std::marker::PhantomData }\n  }\n"
        f"  fn put(&self, value: $H({kept})) {{ unsafe {{ *(self.address as *mut $H({kept})) = value }} }}\n}}")
    use = "Handle<_>" if not hidden else "Handle"
    return variant(name, functions,
                   T("mut $H(_) c = $M($V;_);\n  " + (
                       f"{use} first{{c}};\n  {use} h = first;" if copied else f"{use} h{{c}};"),
                     "let mut c = $M($V;_);\n  " + (
                         "let first = Handle::new(&mut c);\n  let h = first;" if copied
                         else "let h = Handle::new(&mut c);")),
                   T("h.put($M($O;_));", "h.put($M($O;_));"), Pair("read(c)", "read(&c)"),
                   assigns=True, second="" if hidden else "replaces", never=hidden, static=hidden,
                   holders=COPYABLE, imports=("std.memory",))


HIDDEN_BORROWS = Group(
    "`RawCell<T>` makes a value in bytes that it owns, and shows the value's type: in Rust "
    "`MaybeUninit` bytes with `PhantomData<T>`. `Bytes`, an interface and an untyped address do "
    "not show it. Such a type may keep only what borrows nothing or is `static` (RFC 0021, "
    "LC-9), which is `T: 'static` and `dyn Look` in Rust, whether the owner ends early or not.", (
        Shape("raw_cell", (
            raw_cell("construct", ("s.put($M($O;_));", "s.put($M($O;_));")),
            raw_cell("move_in", ("s.move_in($M($O;_));", "s.move_in($M($O;_));")),
            raw_cell("through_function", ("fill(s, $O);", "fill(&mut s, $O);"),
                     ("void fill<lifetime a>(mut RawCell<$H(a)>& s, $P x) { s.put($M(x;a)); }",
                      "fn fill<'a>(s: &mut RawCell<$H(a)>, x: $P) { s.put($M(x;a)) }")),
            raw_cell("through_unwritten", ("fill(s, $O);", "fill(&mut s, $O);"),
                     ("void fill(mut RawCell<$H(e)>& s, $E x) { s.put($M(x;_)); }",
                      "fn fill<'a>(s: &mut RawCell<$H(a)>, x: $P) { s.put($M(x;a)) }")))),
        Shape("raw_bytes", (raw_bytes("construct", "put"), raw_bytes("move_in", "move_in"),
                            raw_bytes("value", "put", value=True)),
              also=("string/class/raw_bytes.construct/once/ends/value",
                    "element/nested/raw_bytes.move_in/if/ends/value")),
        Shape("interface_owner", (
            looks("shown", "shown"), looks("hidden", "hidden"), looks("value", "value"),
            looks("inline_hidden", "hidden"), looks("inline_value", "value")),
              also=("string/class/interface_owner.hidden/once/ends/value",
                    "element/nested/interface_owner.inline_hidden/once/ends/value")),
        Shape("erased_reference", (
            makes("copy", HOLD[0] + "auto fn = [c]() -> int { return read(c); };\n"
                  "  std::function_ref<int()> call{fn};",
                  HOLD[1] + "let f = move || read(&c);\n  let call: &dyn Fn() -> i32 = &f;",
                  holders=COPYABLE, imports=("std.functional",)),
            makes("object", "Reader<_> fn{$M($O;_)};\n  std::function_ref<int()> call{fn};",
                  "let f = Reader { seen: $M($O;_) };\n  let f = || f.call();\n"
                  "  let call: &dyn Fn() -> i32 = &f;", T(*READER),
                  holders=COPYABLE, imports=("std.functional",)),
            makes("in_vector", HOLD[0] + "auto fn = [c]() -> int { return read(c); };\n"
                  "  mut std::vector<std::function_ref<int()>> out{};\n"
                  "  out.push_back(std::function_ref<int()>(fn));",
                  HOLD[1] + "let f = move || read(&c);\n  let mut out: Vec<&dyn Fn() -> i32> = "
                  "Vec::new();\n  out.push(&f);",
                  read=CALL_FIRST, holders=COPYABLE, imports=("std.functional",)),
            makes("any", HOLD[0] + "AnyRef<_> any{c};", HOLD[1] + "let any = AnyRef::new(&c);",
                  T(*ANY), read=Pair("look(any)", "look(&any)"), imports=("std.memory",)))),
        Shape("untyped_handle", (handle("shown"), handle("copied", copied=True),
                                 handle("hidden", hidden=True)),
              also=("string/class/untyped_handle.hidden/once/ends/value",)),
        # The borrow arrives only through an address that was computed.
        Shape("pointer_step", (
            variant("next_element", NONE, T(
                "mut $H(_)[2] all = {$M($V;_), $M($V;_)};", "let mut all = [$M($V;_), $M($V;_)];"),
                T("unsafe { *(&all[0] + 1) = $M($O;_); }",
                  "unsafe { *all.as_mut_ptr().add(1) = $M($O;_); }"),
                Pair("read(all[1])", "read(&all[1])"), None, holders=COPYABLE, assigns=True),)),
    ))

# Functions whose body the program does not have ----------------------------------------

def elsewhere(name: str, gti: str, body: str, rust: str, before, store, read: Pair,
              whole: Pair | None = UNUSED, extra=("", ""), **options) -> Route:
    """`gti` declares and `body` defines. Rust has the same signature, also without a body."""
    linked = variant(name, T(f"{extra[0]}{gti};\n{gti} {body}", ""), before, store, read, whole, **options)
    return replace(linked, linked=linked, functions=T(
        f"{extra[0]}{gti};", extra[1] + f'unsafe extern "Rust" {{ {rust}; }}'))


KEEPS = (T("keep(out, $O);", "keep(&mut out, $O);"), FIRST, OUT)
MADE_MEMBER = (NONE, T("$H(_) c = make($O);", "let c = make($O);"), Pair("read(c)", "read(&c)"))
ELSEWHERE = Group(
    "A function is declared, and its body is in another part of the program. The Rust "
    "program declares it in an `extern` block. Only the signature says what the body does. "
    "A body that stores without saying so is an error where it is, so the Rust program has "
    "it. The programs that run have all the bodies.", (
        Shape("body_elsewhere", (
            elsewhere("keeps", "void keep<lifetime a>(mut std::vector<$H(a)>& out, $P x)",
                      "{ out.push_back($M(x;a)); }",
                      "safe fn keep<'a>(out: &mut Vec<$H(a)>, x: $P)", vector("$H(_)"), *KEEPS),
            replace(elsewhere("keeps_silently", "void keep(mut std::vector<$H(e)>& out, $E x)",
                              "{ out.push_back($M(x;_)); }", "", vector("$H(_)"), *KEEPS,
                              never=True, unrelated=True),
                    functions=T("void keep(mut std::vector<$H(e)>& out, $E x);",
                                "fn keep<'a, 'b>(out: &mut Vec<$H(a)>, x: $Q) { out.push($M(x;a)) }")),
            elsewhere("makes", "$H(a) make<lifetime a>($P x)", "{ return $M(x;a); }",
                      "safe fn make<'a>(x: $P) -> $H(a)", *MADE_MEMBER, repeatable=False,
                      raw="body_elsewhere.makes_unwritten"),
            elsewhere("makes_unwritten", "$H(e) make($E x)", "{ return $M(x;_); }",
                      "safe fn make<'a>(x: $P) -> $H(a)", *MADE_MEMBER, repeatable=False),
            elsewhere("looks", "void look($H(e)& c, $E x)", "{ int seen = read(c); }",
                      "safe fn look<'a, 'b>(c: &$H(b), x: $P)",
                      T("$H(_) c = $M($V;_);", "let c = $M($V;_);"),
                      T("look(c, $O);", "look(&c, $O);"), Pair("read(c)", "read(&c)"))),
              also=("string/class/body_elsewhere.keeps/once/ends/value",
                    "string/class/body_elsewhere.makes/once/write/value",
                    "string/class/body_elsewhere.makes_unwritten/once/none/value",
                    "field/class/body_elsewhere.makes_unwritten/once/move/value",
                    "int/list/body_elsewhere.makes_unwritten/once/write/value")),
    ))

# Library owners -------------------------------------------------------------------------

def owner(name: str, before: tuple[str, str], store: tuple[str, str], read: tuple[str, str],
          module: str, **options) -> Route:
    return variant(name, NONE, T(*before), T(*store), Pair(*read), None, imports=(f"std.{module}",),
                   **options)


def made(name: str, store: tuple[str, str], read: tuple[str, str], module: str, **options) -> Route:
    """The borrow and what keeps it are made in the same scope."""
    return owner(name, ("", ""), store, read, module, repeatable=False, **options)


def holds(name: str, module: str, gti: str, rust: str, method: str, add: str,
          first=("read(out.front())", "read(out.front().unwrap())")) -> Route:
    """A container that starts empty and gets the borrow through a method."""
    return owner(name, (f"mut {gti} out{{}};", f"let mut out = {rust}::new();"),
                 (f"out.{method}($M($O;_));", f"out.{add}($M($O;_));"), first, module)


KEYED = "read(out.at(1))", "read(&out[&1])"
ROW = ("mut std::vector<$H(_)> row{}; row.push_back($M($O;_)); ",
       "let mut row = Vec::new(); row.push($M($O;_)); ")
def rows(name: str, gti: str, rust: str, add: tuple[str, str],
         keyed: bool = False) -> tuple[Route, ...]:
    """A container gets a list of holders, in the function that has the owner or in a callee."""
    types = f"std::{gti}std::vector<$H(@)>>", f"std::collections::{rust}Vec<$H(@)>>"
    kept = [part.replace("@", "a") for part in types]
    find = ("int k = 1;\n  for (auto& item : c.at(k)) { return read(item); }",
            "for item in &c[&1] { return read(item); }") if keyed else (
            "for (auto& row : c) { for (auto& item : row) { return read(item); } }",
            "for row in c { for item in row { return read(item); } }")
    look = (f"int first({types[0].replace('@', 'e')}& c) {{\n  {find[0]}\n  return 9;\n}}",
            f"fn first<'a>(c: &{kept[1]}) -> i32 {{\n  {find[1]}\n  9\n}}")
    fill = (f"void keep<lifetime a>(mut {kept[0]}& out, $P x) {{\n"
            f"  mut std::vector<$H(a)> row{{}}; row.push_back($M(x;a)); {add[0]}\n}}",
            f"fn keep<'a>(out: &mut {kept[1]}, x: $P) {{\n"
            f"  let mut row = Vec::new(); row.push($M(x;a)); {add[1]}\n}}")
    module = gti.split("<")[0]
    options = dict(imports=(f"std.{module}", "std.utility"))
    before = T(f"mut {types[0].replace('@', '_')} out{{}};", f"let mut out = std::collections::{rust.split('<')[0]}::new();")
    read = Pair("first(out)", "first(&out)")
    return (variant(name, T(*look), before, T(ROW[0] + add[0], ROW[1] + add[1]), read, None, **options),
            variant(f"{name}_in_callee", T(*(f"{a}\n{b}" for a, b in zip(look, fill))), before,
                    T("keep(out, $O);", "keep(&mut out, $O);"), read, None, **options))


ROWS = Shape("list_in_container", (
    *rows("deque_back", "deque<", "VecDeque<", ("out.push_back(std::move(row));", "out.push_back(row);")),
    *rows("deque_front", "deque<", "VecDeque<", ("out.push_front(std::move(row));", "out.push_front(row);")),
    *rows("list", "list<", "LinkedList<", ("out.push_back(std::move(row));", "out.push_back(row);")),
    *rows("forward_list", "forward_list<", "LinkedList<",
          ("out.push_front(std::move(row));", "out.push_front(row);")),
    *rows("unordered_map", "unordered_map<int, ", "HashMap<i32, ",
          ("out.insert(1, std::move(row));", "out.insert(1, row);"), True),
    *rows("unordered_map_slot", "unordered_map<int, ", "HashMap<i32, ",
          ("int k = 1; out.get_or_insert(k) = std::move(row);", "*out.entry(1).or_insert(Vec::new()) = row;"), True)))
def owns_itself(name: str, parts: tuple[tuple[str, tuple[str, ...]], ...], reads: bool) -> Route:
    """`parts` are types and the types that they own. `out` is one of the first type."""
    gti, rust = [], []
    if reads:
        gti.append("void look<T>(T& x) {}")
        rust.append("fn look<T>(x: &T) {}")
    for kind, owned in parts:
        fields = [(f"f{i}", other) for i, other in enumerate(owned)]
        gti.append(f"struct {kind}<T> {{\n  mut T value;\n" + "".join(
            f"  mut std::unique_ptr<{other}<T>> {field} = std::unique_ptr<{other}<T>>();\n"
            for field, other in fields) + f"  {kind}(mut T value) : value(std::move(value)) {{}}\n"
            + (f"  ~{kind}() {{ look(this.value); }}\n" if reads else "") + "};")
        rust.append(f"struct {kind}<T> {{ value: T, " + ", ".join(
            f"{field}: Option<Box<{other}<T>>>" for field, other in fields) + " }")
        if reads:
            rust.append(f"impl<T> Drop for {kind}<T> {{ fn drop(&mut self) {{ look(&self.value); }} }}")
    first, owned = parts[0]
    empty = ", ".join(f"f{i}: None" for i in range(len(owned)))
    return variant(name + "_reads" * reads, T("\n".join(gti), "\n".join(rust)), NONE,
                   T(ROW[0] + f"{first}<std::vector<$H(_)>> out{{std::move(row)}};",
                     ROW[1] + f"let out = {first} {{ value: row, {empty} }};"),
                   Pair("read(out.value[0u64])", "read(&out.value[0])"), None, repeatable=False,
                   imports=("std.memory", "std.utility"))


# Types that own others of themselves, as the nodes of a list do. The attribute of a library's
# destructor does not help them: each is judged by what it owns (LC-8).
SELF_OWNING = Shape("self_owning", tuple(
    owns_itself(name, parts, reads) for name, parts in (
        ("one_field", (("Node", ("Node",)),)), ("two_fields", (("Node", ("Node", "Node")),)),
        ("two_types", (("Node", ("Other",)), ("Other", ("Node",))))) for reads in (False, True)))
TWO = "{$M($V;_), $M($V;_)}", "[$M($V;_), $M($V;_)]"
LIBRARY = Group(
    "`std::optional` is `Option`, `std::pair` a tuple, `expected` `Result`, a fixed array "
    "and `std::array` `[T; N]`, `std::unique_ptr` `Box`, `std::shared_ptr` `Rc`, "
    "`std::ref_cell` `RefCell`, `std::deque` and `std::queue` `VecDeque`, `std::list` "
    "and `std::forward_list` `LinkedList`, `std::map` `BTreeMap`, `std::unordered_map` `HashMap`. Destroying one reads "
    "no borrow that it holds, in both languages. `std::swap` is `mem::swap` and "
    "`std::exchange` `mem::replace`.", (
        Shape("wrapper", (
            owner("optional_assign", ("mut std::optional<$H(_)> out{};", "let mut out = None;"),
                  ("out = std::optional<$H(_)>($M($O;_));", "out = Some($M($O;_));"),
                  ("read(out.value())", "read(out.as_ref().unwrap())"), "optional"),
            owner("optional_emplace", ("mut std::optional<$H(_)> out{};", "let mut out = None;"),
                  ("out.emplace($M($O;_));", "out.insert($M($O;_));"),
                  ("read(out.value())", "read(out.as_ref().unwrap())"), "optional",
                  holders=("class", "nested", "list")),  # GTI-S2014 refuses to emplace an enum
            made("optional_fallback", ("std::optional<$H(_)> none{};\n  $H(_) out = none.value_or($M($O;_));",
                                       "let none = None;\n  let out = none.unwrap_or($M($O;_));"),
                 ("read(out)", "read(&out)"), "optional", holders=COPYABLE),
            made("pair", ("std::pair<int, $H(_)> out = std::pair<int, $H(_)>(3, $M($O;_));",
                          "let out = (3, $M($O;_));"), ("read(out.second)", "read(&out.1)"), "utility"),
            owner("pair_field", ("mut std::pair<int, $H(_)> out = std::pair<int, $H(_)>(3, $M($V;_));",
                                 "let mut out = (3, $M($V;_));"),
                  ("out.second = $M($O;_);", "out.1 = $M($O;_);"),
                  ("read(out.second)", "read(&out.1)"), "utility", assigns=True, second="replaces"),
            made("expected", ("expected<$H(_), int> out = $M($O;_);",
                              "let out: Result<$H(_), i32> = Ok($M($O;_));"),
                 ("read(out.value())", "read(out.as_ref().unwrap())"), "utility"),
            made("unique", ("std::unique_ptr<$H(_)> out = std::make_unique<$H(_)>($M($O;_));",
                            "let out = Box::new($M($O;_));"), ("read(*out)", "read(&*out)"), "memory"),
            made("shared", ("std::shared_ptr<$H(_)> out = std::make_shared<$H(_)>($M($O;_));",
                            "let out = std::rc::Rc::new($M($O;_));"),
                 ("read(*out)", "read(&*out)"), "memory"),
            owner("ref_cell", ("mut std::ref_cell<$H(_)> out{$M($V;_)};",
                               "let out = std::cell::RefCell::new($M($V;_));"),
                  ("[[discard]] out.replace($M($O;_));", "out.replace($M($O;_));"),
                  ("read(*out.borrow())", "read(&*out.borrow())"), "ref_cell", second="replaces"))),
        ROWS, SELF_OWNING,
        Shape("container", (
            made("fixed_array", ("$H(_) out[1] = {$M($O;_)};", "let out = [$M($O;_)];"),
                 ("read(out[0])", "read(&out[0])"), "utility"),
            owner("fixed_array_element", (f"mut $H(_) out[2] = {TWO[0]};", f"let mut out = {TWO[1]};"),
                  ("out[1] = $M($O;_);", "out[1] = $M($O;_);"), ("read(out[1])", "read(&out[1])"),
                  "utility", assigns=True, second="replaces"),
            owner("array_element", (f"mut std::array<$H(_), 2> out = std::array<$H(_), 2>({TWO[0]});",
                                    f"let mut out = {TWO[1]};"),
                  ("out[1] = $M($O;_);", "out[1] = $M($O;_);"), ("read(out[1])", "read(&out[1])"),
                  "array", assigns=True, second="replaces"),
            owner("vector_element", ("mut std::vector<$H(_)> out{}; out.push_back($M($V;_));",
                                     "let mut out = vec![$M($V;_)];"),
                  ("out[0u64] = $M($O;_);", "out[0] = $M($O;_);"), ("read(out[0u64])", "read(&out[0])"),
                  "utility", assigns=True, second="replaces"),
            owner("insert", ("mut std::vector<$H(_)> out{};", "let mut out = Vec::new();"),
                  ("out.insert(0u64, $M($O;_));", "out.insert(0, $M($O;_));"),
                  ("read(out[0u64])", "read(&out[0])"), "utility"),
            holds("deque", "deque", "std::deque<$H(_)>", "std::collections::VecDeque", "push_back", "push_back"),
            holds("list", "list", "std::list<$H(_)>", "std::collections::LinkedList", "push_back", "push_back"),
            holds("queue", "queue", "std::queue<$H(_)>", "std::collections::VecDeque", "push", "push_back"),
            owner("map", ("mut std::map<int, $H(_)> out{};",
                          "let mut out = std::collections::BTreeMap::new();"),
                  ("out.insert(1, $M($O;_));", "out.insert(1, $M($O;_));"), KEYED, "map"),
            owner("unordered_map", ("mut std::unordered_map<int, $H(_)> out{};",
                                    "let mut out = std::collections::HashMap::new();"),
                  ("out.insert_or_assign(1, $M($O;_));", "out.insert(1, $M($O;_));"), KEYED, "unordered_map"),
            owner("nested", ("mut std::vector<std::vector<$H(_)>> out{};", "let mut out = Vec::new();"),
                  (ROW[0] + "out.push_back(std::move(row));", ROW[1] + "out.push(row);"),
                  ("read(out[0u64][0u64])", "read(&out[0][0])"), "utility"),
            made("copied_out", ("mut std::vector<$H(_)> row{}; row.push_back($M($O;_));\n  $H(_) out = row[0u64];",
                                "let row = vec![$M($O;_)];\n  let out = row[0];"),
                 ("read(out)", "read(&out)"), "utility", holders=COPYABLE),
            replace(owner("from_loop", ("mut std::vector<$H(_)> out{};", "let mut out = Vec::new();"),
                          ("for (auto& item : o) { out.push_back($M(item;_)); }",
                           "for item in o.iter() { out.push($M(item;_)); }"),
                          ("read(out[0u64])", "read(&out[0])"), "utility"), owners=("element",)))),
        Shape("exchanged", (
            variant("swap_in_callee", T(
                "void both<lifetime a>(mut $H(a)& x, mut $H(a)& y) { std::swap(x, y); }",
                "fn both<'a>(x: &mut $H(a), y: &mut $H(a)) { std::mem::swap(x, y); }"),
                T("mut $H(_) out = $M($V;_);", "let mut out = $M($V;_);"),
                T("{ mut $H(_) other = $M($O;_); both(out, other); }",
                  "{ let mut other = $M($O;_); both(&mut out, &mut other); }"),
                Pair("read(out)", "read(&out)"), None, imports=("std.utility",), second="replaces"),
            variant("swap_fields", T(
                "struct Kept<lifetime a> {\n  mut $H(a) item;\n  Kept(mut $H(a) item) : item(std::move(item)) {}\n};",
                "struct Kept<'a> { item: $H(a) }"),
                T("mut Kept<_> out{$M($V;_)};", "let mut out = Kept { item: $M($V;_) };"),
                T("{ mut Kept<_> other{$M($O;_)}; std::swap(out.item, other.item); }",
                  "{ let mut other = Kept { item: $M($O;_) }; std::mem::swap(&mut out.item, &mut other.item); }"),
                Pair("read(out.item)", "read(&out.item)"), None, imports=("std.utility",), second="replaces"),
            owner("swap", ("mut $H(_) out = $M($V;_);", "let mut out = $M($V;_);"),
                  ("{ mut $H(_) other = $M($O;_); std::swap(out, other); }",
                   "{ let mut other = $M($O;_); std::mem::swap(&mut out, &mut other); }"),
                  ("read(out)", "read(&out)"), "utility", second="replaces"),
            owner("exchange", ("mut $H(_) out = $M($V;_);", "let mut out = $M($V;_);"),
                  ("[[discard]] std::exchange(out, $M($O;_));",
                   "let _ = std::mem::replace(&mut out, $M($O;_));"),
                  ("read(out)", "read(&out)"), "utility", second="replaces"),
            made("exchange_old", ("mut $H(_) c = $M($O;_);\n  $H(_) out = std::exchange(c, $M($V;_));",
                                  "let mut c = $M($O;_);\n  let out = std::mem::replace(&mut c, $M($V;_));"),
                 ("read(out)", "read(&out)"), "utility"),
            owner("swap_vectors", ("mut std::vector<$H(_)> out{};", "let mut out = Vec::new();"),
                  ("{ " + ROW[0] + "std::swap(out, row); }",
                   "{ " + ROW[1] + "std::mem::swap(&mut out, &mut row); }"),
                  ("read(out[0u64])", "read(&out[0])"), "utility"),
            owner("swap_method", ("mut std::vector<$H(_)> out{};", "let mut out = Vec::new();"),
                  ("{ " + ROW[0] + "out.swap(row); }", "{ " + ROW[1] + "std::mem::swap(&mut out, &mut row); }"),
                  ("read(out[0u64])", "read(&out[0])"), "utility"))),
    ))

# Globals --------------------------------------------------------------------------------

STATE = ("mut int total = 1;\nmut int other = 5;\n",
         "struct State { total: i32, other: i32 }\n")
KEPT = "$M(total;_)", "$M(&state.total;_)"


def touched(name: str, gti: str, rust: str, call=("touch();", "touch(&mut state);"), *,
            linked: str = "", begin=("", "let mut state = State { total: 1, other: 5 };"),
            kept=KEPT, **options) -> tuple[Route, Route]:
    """`call` runs while a borrow of a global is in use, and in the twin after its last use."""
    store = f"$H(_) c = {kept[0]};", f"let c = {kept[1]};"
    routes = []
    for suffix, finish, read, live in (
            ("", call, ("read(c)", "read(&c)"), True),
            ("_later", (f"int number = read(c);\n  {call[0]}", f"let number = read(&c);\n  {call[1]}"),
             ("number", "number"), False)):
        route = variant(
            name + suffix, T(STATE[0] + gti, STATE[1] + rust), T(*begin), T(*store), Pair(*read),
            None, repeatable=False, never=live, inner=True, twin=f"global_state.{name}",
            owners=("int",), finish=T(*finish), **options)
        if linked:
            route = replace(route, linked=replace(route, functions=T(STATE[0] + linked, "")))
        routes.append(route)
    return tuple(routes)


def through(name: str, gti: str, rust: str, call=("touch();", "touch(&mut state);"), **options):
    return touched(name, "void set() { total = 5; }\n" + gti,
                   "fn set(state: &mut State) { state.total = 5; }\n" + rust, call, **options)


def returned(name: str, gti: str, rust: str, before_gti: str, before_rust: str, write, read) -> tuple[Route, ...]:
    """A function returns the borrow of the global."""
    wrong, right = touched(name, gti, rust, write)
    first = {True: Pair(*read), False: Pair("number", "number")}
    return tuple(replace(
        route, store=T(before_gti, before_rust), read=first[route.never], holders=ONE,
        finish=T(*(write if route.never else (f"int number = {read[0]};\n  {write[0]}",
                                              f"let number = {read[1]};\n  {write[1]}"))))
        for route in (wrong, right))


GLOBALS = Group(
    "A mutable global is like a hidden `mut` parameter of each function that uses it, itself or "
    "through a function that it calls. Safe Rust has no such global, so its program passes what the "
    "function uses through the same functions.", (
        Shape("global_state", (
            *touched("written", "void touch() { total = 5; }", "fn touch(state: &mut State) { state.total = 5; }"),
            *touched("directly", "", "", ("total = 5;", "state.total = 5;")),
            # `touch` does not change what is borrowed, so its Rust twin gets only what it uses.
            *(replace(route, never=False) for route in touched(
                "part_of_global", "struct Whole { mut int left = 1; mut int right = 5; Whole() = default; };\n"
                     "mut Whole whole{};\nvoid touch() { whole.right = 6; }",
                     "struct Whole { left: i32, right: i32 }\n"
                     "fn touch(right: &mut i32) { *right = 6; }",
                     ("touch();", "touch(&mut whole.right);"),
                     begin=("", "let mut whole = Whole { left: 1, right: 5 };"),
                     kept=("$M(whole.left;_)", "$M(&whole.left;_)"))[:1]),
            *(replace(route, never=False) for route in touched(
                "other_global", "void touch() { other = 6; }", "fn touch(other: &mut i32) { *other = 6; }",
                ("touch();", "touch(&mut state.other);"))[:1]),
            *(replace(route, never=False) for route in touched(
                "read_in_function", "void touch() { int now = total; }",
                "fn touch(state: &State) { let now = state.total; }", ("touch();", "touch(&state);"))[:1]),
            *through("callee", "void touch() { set(); }", "fn touch(state: &mut State) { set(state); }"),
            *through("destructor", "class Guard {\npublic:\n  Guard() {}\n  ~Guard() { set(); }\n};\n"
                     "void touch() { Guard guard{}; }",
                     "struct Guard<'s> { state: &'s mut State }\n"
                     "impl<'s> Drop for Guard<'s> { fn drop(&mut self) { set(self.state); } }\n"
                     "fn touch(state: &mut State) { let guard = Guard { state }; }"),
            *through("function_value", "void touch<F>(F action) { action(); }",
                     "fn touch(state: &mut State, action: fn(&mut State)) { action(state); }",
                     ("touch(set);", "touch(&mut state, set);")),
            *through("function_object", "void touch(std::function<void()>& action) { action(); }",
                     "fn touch(state: &mut State, action: &dyn Fn(&mut State)) { action(state); }",
                     ("std::function<void()> action = std::function<void()>([]() { set(); });\n  touch(action);",
                      "let action = |state: &mut State| set(state);\n  touch(&mut state, &action);"),
                     imports=("std.functional",)),
            *through("lambda", "", "", ("auto touch = []() { set(); };\n  touch();",
                                        "let touch = |state: &mut State| set(state);\n  touch(&mut state);")),
            *through("interface", "interface Action { void run(); };\n"
                     "class Setter : public Action {\npublic:\n  Setter() {}\n  void run() override { set(); }\n};\n"
                     "void touch(Action& action) { action.run(); }",
                     "trait Action { fn run(&self, state: &mut State); }\nstruct Setter {}\n"
                     "impl Action for Setter { fn run(&self, state: &mut State) { set(state); } }\n"
                     "fn touch(action: &dyn Action, state: &mut State) { action.run(state); }",
                     ("Setter setter{};\n  touch(setter);",
                      "let setter = Setter {};\n  touch(&setter, &mut state);")),
            *touched("without_body", "void touch();", "unsafe extern \"Rust\" { safe fn touch(state: &mut State); }",
                     linked="void touch();\nvoid touch() { total = 5; }"),
            *returned("returned", "int& part() { return total; }",
                      "fn part(state: &mut State) -> &i32 { &state.total }",
                      "int& c = part();", "let c = part(&mut state);",
                      ("total = 5;", "state.total = 5;"), ("c", "*c")),
            *returned("returned_then_call", "int& part() { return total; }\nvoid touch() { total = 5; }",
                      "fn part(state: &mut State) -> &i32 { &state.total }\n"
                      "fn touch(state: &mut State) { state.total = 5; }",
                      "int& c = part();", "let c = part(&mut state);",
                      ("touch();", "touch(&mut state);"), ("c", "*c")),
            variant("stored_in_global",
                    T(STATE[0] + "int one = 1;\nmut $H(static) kept = $M(one;_);",
                      STATE[1] + "static ONE: i32 = 1;"),
                    T("", "let mut state = State { total: 1, other: 5 };\n"
                      "  let mut kept: $H(static) = $M(&ONE;_);"),
                    T("kept = " + KEPT[0] + ";", "kept = " + KEPT[1] + ";"),
                    Pair("read(kept)", "read(&kept)"), None, repeatable=False, never=True, inner=True,
                    owners=("int",), holders=ONE)),
              approximate="the state is a parameter, which a GTI signature does not show"),
    ))

# Temporaries ----------------------------------------------------------------------------

def _temporary(destroyed: bool):
    """`Temp` owns the leaf, `Arrow` a `Temp`, and `Peek` borrows a `Temp`."""
    def functions(c: Context) -> Pair:
        text = c.leaf is TEXT
        kind, value, view = (
            ("std::string", 'std::string("abcdefghijklmnopqrstuvwxyz0123456789")', "this.n.view()")
            if text else ("int", "1", "this.n"))
        if not text and c.leaf is not INT:
            view = "raw_leaf(&this.n)"
        end = {"Temp": "", "Arrow": "", "Peek": ""}
        if destroyed:  # it leaves another number, so a later read shows it
            end = {"Temp": "  ~Temp() { %s }\n" % ("" if text else "this.n = 9;"),
                   "Arrow": "  ~Arrow() {}\n", "Peek": "  ~Peek() {}\n"}
        leaf = c.leaf.elided.gti
        gti = (f"class Temp {{\npublic:\n  mut {kind} n = {value};\n  Temp() {{}}\n{end['Temp']}"
               f"  {leaf} look() {{ return {view}; }}\n  Temp& self() {{ return this; }}\n"
               f"  {leaf} operator[](int index) {{ return {view}; }}\n"
               # `*` must return a reference, so an owner of text has none.
               + ("" if text else f"  {leaf} operator*() {{ return {view}; }}\n") + "};\n"
               "Temp make_temp() { return Temp(); }\n"
               f"class Arrow {{\n  mut Temp inner{{}};\npublic:\n  Arrow() {{}}\n{end['Arrow']}"
               "  Temp& operator->() { return this.inner; }\n};\n"
               "class Peek<lifetime h> {\n  Temp&<h> owner;\npublic:\n"
               f"  Peek(Temp&<h> owner) : owner(owner) {{}}\n{end['Peek']}"
               "  Temp&<this> operator->() { return this.owner; }\n"
               "  Temp&<h> held() { return this.owner; }\n};\n"
               f"{leaf} pick(Temp& x) {{ return x.look(); }}\n"
               f"int number_of({leaf} x) {{ return {c.leaf.read.gti.format('x')}; }}")
        owned, made, look = ("String", 'String::from("abcdefghijklmnopqrstuvwxyz0123456789")',
                             "&str") if text else ("i32", "1", "&i32")
        drops = "".join(f"impl Drop for {n}{g} {{ fn drop(&mut self) {{}} }}\n" for n, g in
                        (("Temp", ""), ("Arrow", ""), ("Peek", "<'_>"))) if destroyed else ""
        rust = (f"struct Temp {{ n: {owned} }}\nimpl Temp {{\n  fn new() -> Self {{ Temp {{ n: {made} }} }}\n"
                f"  fn look(&self) -> {look} {{ &self.n }}\n  fn itself(&self) -> &Temp {{ self }}\n"
                f"  fn at(&self, index: i32) -> {look} {{ &self.n }}\n"
                f"  fn star(&self) -> {look} {{ &self.n }}\n}}\n"
                "fn make_temp() -> Temp { Temp::new() }\nstruct Arrow { inner: Temp }\n"
                "impl Arrow {\n  fn new() -> Self { Arrow { inner: Temp::new() } }\n"
                "  fn arrow(&self) -> &Temp { &self.inner }\n}\n"
                "struct Peek<'h> { owner: &'h Temp }\nimpl<'h> Peek<'h> {\n"
                "  fn new(owner: &'h Temp) -> Self { Peek { owner } }\n"
                "  fn arrow(&self) -> &Temp { self.owner }\n  fn held(&self) -> &'h Temp { self.owner }\n}\n"
                f"fn pick(x: &Temp) -> {look} {{ x.look() }}\nfn same<T: ?Sized>(x: &T) -> &T {{ x }}\n"
                f"fn number_of(x: {look}) -> i32 {{ {c.leaf.read.rust.format('x')} }}\n{drops}")
        return Pair(gti, rust)
    return functions


OF_TEMPORARIES = {
    "receiver": ("Temp().look()", "Temp::new().look()"),
    "call_result": ("make_temp().look()", "make_temp().look()"),
    "argument": ("pick(Temp())", "pick(&Temp::new())"),
    "index": ("Temp()[0]", "Temp::new().at(0)"),
    "dereference": ("*Temp()", "Temp::new().star()"),
    "arrow": ("Arrow()->look()", "Arrow::new().arrow().look()"),
    "chain": ("Temp().self().look()", "Temp::new().itself().look()"),
    "field": ("Temp().n", "same(&Temp::new().n)"),
    "holder": ("Peek<_>(base)->look()", "Peek::new(&base).arrow().look()"),
}


def of_temporary(name: str, expression: tuple[str, str], destroyed: bool) -> tuple[Route, ...]:
    """Kept beyond the statement that made the temporary, or used only within it."""
    options = dict(repeatable=False, inner=True, owners=("int", "string"), holders=("class", "enum"),
                   twin=f"temporary.{name}{'_destroyed' if destroyed else ''}")
    if name == "dereference":  # GTI-S2067 refuses an enum made from an operator's result
        options |= dict(owners=("int",), holders=ONE)
    base = T("Temp base{};", "let base = Temp::new();")
    kind = _temporary(destroyed)

    def expand(form: tuple[str, str]):
        def text(c: Context) -> Pair:
            gti, rust = expression
            if gti == "Temp().n":
                gti = {TEXT: "Temp().n.view()", INT: gti}.get(c.leaf, "raw_leaf(&Temp().n)")
            return T(form[0].replace("@", gti), form[1].replace("@", rust))(c)
        return text

    name += "_destroyed" if destroyed else ""
    return (
        variant(f"{name}_kept", kind, base, expand(("$H(_) c = $M(@;_);", "let c = $M(@;_);")),
                Pair("read(c)", "read(&c)"), None, never=True, **options),
        variant(f"{name}_used", kind, base, expand(("int number = number_of(@);", "let number = number_of(@);")),
                Pair("number", "number"), None, **options))


def of_library(name: str, owner_name: str, expression: tuple[str, str], extra=("", ""), before=("", ""),
               **options) -> tuple[Route, ...]:
    # GTI-S2067 refuses an enum made from an operator's result; a string's view is a method's.
    options |= dict(repeatable=False, inner=True, owners=(owner_name,),
                    holders=("class", "enum") if name == "string" else ONE,
                    twin=f"temporary.library_{name}")
    functions = T(extra[0] + "int number_of($E x) { return $R(x); }",
                  extra[1] + "fn number_of<'a>(x: $E) -> i32 { $R(x) }")

    def store(c: Context) -> Pair:
        made = c.make(Pair(*expression))
        return Pair(f"{c.type().gti} c = {made.gti};", f"let c = {made.rust};")
    return (
        variant(f"library_{name}_kept", functions, T(*before), store,
                Pair("read(c)", "read(&c)"), None, never=True, **options),
        variant(f"library_{name}_used", functions, T(*before),
                T(f"int number = number_of({expression[0]});", f"let number = number_of({expression[1]});"),
                Pair("number", "number"), None, **options))


TEMPORARIES = Group(
    "A temporary is destroyed at the end of its statement. GTI never keeps one longer. Rust does "
    "if a `let` borrows one directly, so the Rust programs reach it only through a call. An "
    "overloaded operator is a method.", (
        Shape("temporary", tuple(
            route for destroyed in (False, True) for name, expression in OF_TEMPORARIES.items()
            for route in of_temporary(name, expression, destroyed)) + (
            # What the temporary borrows lives on, and the signature says that it is that.
            variant("held_by_temporary", _temporary(True), T("Temp base{};", "let base = Temp::new();"),
                    T("$H(_) c = $M(Peek<_>(base).held().look();_);",
                      "let c = $M(Peek::new(&base).held().look();_);"),
                    Pair("read(c)", "read(&c)"), None, repeatable=False, inner=True,
                    owners=("int", "string"), holders=("class", "enum"), twin="temporary.holder_destroyed"),
            *of_library("string", "string",
                        ('std::string("abcdefghijklmnopqrstuvwxyz0123456789").view()',
                         'String::from("abcdefghijklmnopqrstuvwxyz0123456789").as_str()')),
            *of_library("vector", "element", ("numbers()[0u64]", "numbers().first().unwrap()"),
                        ("std::vector<int> numbers() {\n  mut std::vector<int> made{};\n"
                         "  made.push_back(1);\n  return made;\n}\n", "fn numbers() -> Vec<i32> { vec![1] }\n")),
            *of_library("guard", "int", ("*cell.borrow()", "std::ops::Deref::deref(&cell.borrow())"),
                        before=("std::ref_cell<int> cell{1};", "let cell = std::cell::RefCell::new(1);"),
                        imports=("std.ref_cell",)))),
    ))

# `mut` borrows in other places, and borrows of borrows --------------------------------------

CURSOR = ("enum @ Cursor<lifetime a> { at($X target), done };\n"
          "int get(Cursor& c) {\n  switch (c) {\n    case Cursor::at(auto& target): return $D(target);\n"
          "    case Cursor::done: return 9;\n  }\n}\n",
          "enum Cursor<'a> { At($X), Done }\nfn get(c: &Cursor) -> i32 "
          "{ match c { Cursor::At(target) => %s, Cursor::Done => 9 } }\n")


def cursor(extra=("", ""), scoped: bool = False):
    """A payload enum that holds a `mut` reference, and a function that reads through it."""
    def functions(c: Context) -> Pair:
        gti = CURSOR[0].replace("@ ", "class " if scoped else "")
        # Rust matches a borrowed enum, so the payload is a reference to the reference.
        rust = CURSOR[1] % c.owner.mut_read.rust.replace("*{}", "**{}").replace("{{", "{").replace(
            "}}", "}").replace("{}", "target")
        return T(gti + extra[0], rust + extra[1])(c)
    return functions


def placed(name: str, functions, store: tuple[str, str], read: tuple[str, str], **options) -> Route:
    return exclusive(name, functions, store=store, read=read, repeatable=False, whole=None, **options)


AT = "Cursor<_>::at($W)", "Cursor::At($W)"
MUT_PLACES = Shape("mut_placed", (
    placed("payload", cursor(), (f"mut Cursor<_> c = {AT[0]};", f"let mut c = {AT[1]};"),
           ("get(c)", "get(&c)")),
    placed("payload_scoped", cursor(scoped=True), (f"mut Cursor<_> c = {AT[0]};", f"let mut c = {AT[1]};"),
           ("get(c)", "get(&c)")),
    placed("payload_from_function", cursor(("Cursor<a> make<lifetime a>($X x) { return Cursor<a>::at(x); }",
                                            "fn make<'a>(x: $X) -> Cursor<'a> { Cursor::At(x) }")),
           ("mut Cursor<_> c = make($W);", "let mut c = make($W);"), ("get(c)", "get(&c)")),
    placed("payload_in_field", cursor(("class Holds<lifetime a> {\npublic:\n  mut Cursor<a> cursor;\n"
                                       "  Holds($X x) : cursor(Cursor<a>::at(x)) {}\n};",
                                       "struct Holds<'a> { cursor: Cursor<'a> }")),
           ("mut Holds<_> c{$W};", "let c = Holds { cursor: Cursor::At($W) };"),
           ("get(c.cursor)", "get(&c.cursor)")),
    placed("payload_moved_to_field", cursor(("class Holds<lifetime a> {\npublic:\n  mut Cursor<a> cursor;\n"
                                             "  Holds(mut Cursor<a> x) : cursor(std::move(x)) {}\n};",
                                             "struct Holds<'a> { cursor: Cursor<'a> }")),
           (f"mut Holds<_> c{{{AT[0]}}};", f"let c = Holds {{ cursor: {AT[1]} }};"),
           ("get(c.cursor)", "get(&c.cursor)")),
    exclusive("payload_in_vector", cursor(), vector("Cursor<_>"),
              (f"out.push_back({AT[0]});", f"out.push({AT[1]});"), ("get(out[0u64])", "get(&out[0])"), whole=None),
    placed("aggregate", T("struct Agg<lifetime a> { $X to; int other; };",
                          "struct Agg<'a> { to: $X, other: i32 }"),
           ("mut Agg<_> c{.to = $W, .other = 3};", "let c = Agg { to: $W, other: 3 };"),
           ("$D(c.to)", "$D(c.to)")),
    placed("nested_object", T(SLOT[0] + "class Deep<lifetime a> {\npublic:\n  mut Slot<a> slot;\n"
                              "  Deep($X x) : slot(Slot<a>(x)) {}\n};",
                              SLOT[1] + "struct Deep<'a> { slot: Slot<'a> }"),
           ("mut Deep<_> c{$W};", "let c = Deep { slot: Slot { to: $W } };"),
           ("$D(c.slot.to)", "$D(c.slot.to)")),
    placed("pair", T(*SLOT), ("std::pair<int, Slot<_>> c = std::pair<int, Slot<_>>(3, Slot<_>($W));",
                              "let c = (3, Slot { to: $W });"), ("$D(c.second.to)", "$D(c.1.to)"),
           imports=("std.utility",)),
))


def _chain(kind: str, steps: int, local: bool):
    """A function that returns a borrow made in `steps` steps, of its argument or of a local."""
    shared = kind == "shared"

    def functions(c: Context) -> Pair:
        param, step = (c.leaf.param, c.leaf.elided) if shared else (c.owner.mut_type("a"), c.owner.mut_type("e"))
        first = c.borrow("local") if shared else Pair(*(re.sub(r"\bo\b", "local", t) for t in c.owner.mut_borrow))
        declare = Pair(*(t.replace("{}", "local").replace("{{", "{").replace("}}", "}")
                         .replace("local{local}", "local{}") for t in c.owner.declare))
        begin = Pair(f"  {declare.gti}\n", f"  {declare.rust}\n") if local else Pair("", "")
        source = first if local else Pair("x", "x")
        gti = rust = ""
        if kind == "calls":
            names = [f"step{i}" for i in range(1, steps + 1)]
            for i, name in enumerate(names):
                inner = f"{names[i - 1]}(x)" if i else "x"
                gti += f"{param.gti} {name}<lifetime a>({param.gti} x) {{ return {inner}; }}\n"
                rust += f"fn {name}<'a>(x: {param.rust}) -> {param.rust} {{ {inner} }}\n"
            last = Pair(*(f"{names[-1]}({t})" for t in source))
        elif kind == "fields":
            gti = f"class Hold<lifetime a> {{\npublic:\n  {param.gti} to;\n  Hold({param.gti} to) : to(to) {{}}\n}};\n"
            rust = f"struct Hold<'a> {{ to: {param.rust} }}\n"
            for i in range(1, steps + 1):
                begin = Pair(begin.gti + f"  mut Hold<_> h{i}{{{source.gti}}};\n",
                             begin.rust + f"  let h{i} = Hold {{ to: {source.rust} }};\n")
                source = Pair(f"h{i}.to", f"h{i}.to")
            last = source
        else:
            again = Pair("{}", "&*{}" if shared else "&mut *{}")
            for i in range(1, steps + 1):
                begin = Pair(begin.gti + f"  {step.gti} r{i} = {source.gti};\n",
                             begin.rust + f"  let r{i} = {source.rust};\n")
                source = Pair(f"r{i}", again.rust.format(f"r{i}"))
            last = source
        return Pair(gti + f"{param.gti} chain<lifetime a>({param.gti} x) {{\n{begin.gti}  return {last.gti};\n}}",
                    rust + f"fn chain<'a>(x: {param.rust}) -> {param.rust} {{\n{begin.rust}  {last.rust}\n}}")
    return functions


def chains(kind: str, steps: int) -> tuple[Route, Route]:
    name, options = f"{kind}_{steps}", dict(repeatable=False, holders=ONE, twin=f"reborrow_chain.{kind}_{steps}")
    if kind == "shared":
        store, read = T("$E r = chain($O);", "let r = chain($O);"), T("$R(r)", "$R(r)")
    else:
        store, read = T("$Z r = chain($W);", "let r = chain($W);"), T("$D(r)", "$D(r)")
        options["exclusive"] = True
    return (variant(name, _chain(kind, steps, False), NONE, store, read, None, **options),
            variant(f"{name}_of_local", _chain(kind, steps, True), NONE, store, read, None,
                    never=True, inner=True, **options))


def part_chains(mut: bool, steps: int) -> tuple[Route, ...]:
    """The same with a part of an object that holds a borrow: of `this`, or of a local one."""
    word, kind, ref = ("mut ", "part_mut", "&mut ") if mut else ("", "part", "&")
    name = f"{kind}_{steps}"
    gti = "".join(f"    {word}int& r{i} = {f'r{i - 1}' if i > 1 else '@.n'};\n" for i in range(1, steps + 1))
    rust = "".join(f"    let r{i} = {f'{ref}*r{i - 1}' if i > 1 else f'{ref}@.n'};\n" for i in range(1, steps + 1))

    def functions(local: bool):
        first = (f"    {word}Keep<_> own{{this.link}};\n", "    let mut own = Keep::new(self.link);\n"
                 ) if local else ("", "")
        root = ("own", "own") if local else ("this", "self")
        return T(f"class Keep<lifetime a> {{\npublic:\n  mut int n = 1;\n  $P link;\n"
                 f"  Keep($P link) : link(link) {{}}\n  {word}int& part() {word}{{\n{first[0]}"
                 + gti.replace("@", root[0]) + f"    return r{steps};\n  }}\n}};",
                 "struct Keep<'a> { n: i32, link: $P }\nimpl<'a> Keep<'a> {\n"
                 "  fn new(link: $P) -> Self { Keep { n: 1, link } }\n"
                 f"  fn part({ref}self) -> {ref}i32 {{\n{first[1]}" + rust.replace("@", root[1])
                 + f"    r{steps}\n  }}\n}}")
    return tuple(variant(
        name + suffix, functions(local), T(f"{word}Keep<_> keep{{$V}};", "let mut keep = Keep::new($V);"),
        T(f"{word}int& r = keep.part();", "let r = keep.part();"), Pair("r", "*r"), None,
        repeatable=False, never=local, inner=True, owners=("int", "field", "element"), holders=ONE,
        twin=f"reborrow_chain.{name}") for suffix, local in (("", False), ("_of_local", True)))


CHAINS = Shape("reborrow_chain", tuple(
    route for kind in ("shared", "mut", "fields", "calls") for steps in (1, 2, 3)
    for route in chains(kind, steps)) + tuple(
    route for mut in (False, True) for steps in (1, 2, 3) for route in part_chains(mut, steps)))
MORE_MUT = Group("As `mut` borrows above. A payload enum is an `enum`, a designated initializer a "
                 "struct expression.", (MUT_PLACES, CHAINS))

# Async -----------------------------------------------------------------------------

TICK = ("async uint64_t tick() { await std::async::yield_now(); return 1u64; }\n",
        "async fn tick() -> u64 { 1 }\n")


def awaited(name: str, functions: tuple[str, str], store: tuple[str, str], before=None,
            read: Pair = FIRST, whole: Pair | None = OUT, **options) -> Route:
    return variant(name, T(TICK[0] + functions[0], TICK[1] + functions[1]),
                   before or vector("$H(_)"), T(*store), read, whole, awaits=True,
                   imports=("std.async",), **options)


def keeps(name: str, body: str, rust: str, unwritten: bool = False, task: bool = False,
          **options) -> Route:
    """An async function that stores in its caller's list.

    The frame of a call that is awaited at once is part of its caller's frame. A `task` has
    an allocation of its own, whose release the memory check sees.
    """
    head = ("async int keep(mut std::vector<$H(e)>& out, $E x)" if unwritten else
            "async int keep<lifetime a>(mut std::vector<$H(a)>& out, $P x)")
    store = ("{ auto task = keep(out, $O); [[discard]] await task; }",
             "{ let task = keep(&mut out, $O); task.await; }") if task else (
                 "[[discard]] await keep(out, $O);", "keep(&mut out, $O).await;")
    return awaited(name, (f"{head} {{ {body} return 1; }}",
                          f"async fn keep<'a>(out: &mut Vec<$H(a)>, x: $P) -> i32 {{ {rust} 1 }}"),
                   store, **options)


def builds(name: str, local: bool, unwritten: bool) -> Route:
    head, region = (("async $H(e) build($E x)", "_") if unwritten else
                    ("async $H(a) build<lifetime a>($P x)", "a"))
    start, value = ("$L ", "$l") if local else ("", "x")
    return awaited(name, (f"{head} {{ {start}{WAIT[0]} return $M({value};{region}); }}",
                          f"async fn build<'a>(x: $P) -> $H(a) {{ {start}{WAIT[1]} $M({value};a) }}"),
                   ("{ auto task = build($O); out.push_back(await task); }",
                    "{ let task = build($O); out.push(task.await); }"), never=local, inner=local,
                   raw=f"async_result.{'local' if local else 'parameter'}_unwritten")


def tasks(name: str, functions: tuple[str, str], store: tuple[str, str], **options) -> Route:
    """The task holds the borrow until it is awaited, and then nothing does."""
    return awaited(name, functions, store, NONE, Pair("await task", "task.await"), None,
                   repeatable=False, **options)


WAIT = "[[discard]] await tick();", "tick().await;"

ASYNC = Group(
    "`std::task<T>` is a future. A GTI task starts at the call and must be awaited; a Rust "
    "future starts when it is awaited and may be dropped. Both hold the borrows of their "
    "arguments until then.", (
        Shape("async_store", (
            keeps("after_await", f"{WAIT[0]} out.push_back($M(x;a));", f"{WAIT[1]} out.push($M(x;a));"),
            keeps("before_await", f"out.push_back($M(x;a)); {WAIT[0]}", f"out.push($M(x;a)); {WAIT[1]}"),
            keeps("unwritten", f"{WAIT[0]} out.push_back($M(x;_));", f"{WAIT[1]} out.push($M(x;a));",
                  unwritten=True),
            keeps("local", f"$L {WAIT[0]} out.push_back($M($l;a));", f"$L {WAIT[1]} out.push($M($l;a));",
                  task=True, never=True, inner=True))),
        Shape("async_result", (
            builds("parameter", False, False), builds("parameter_unwritten", False, True),
            builds("local", True, False), builds("local_unwritten", True, True))),
        Shape("held_across_await", (
            awaited("in_list", ("", ""), ("out.push_back($M($O;_));", "out.push($M($O;_));"),
                    finish=T(*WAIT)),
            awaited("in_local", ("", ""), ("$H(_) c = $M($O;_);", "let c = $M($O;_);"), NONE,
                    Pair("read(c)", "read(&c)"), UNUSED, finish=T(*WAIT), repeatable=False))),
        Shape("task_argument", (
            tasks("borrow", (f"async int hold<lifetime a>($P x) {{ {WAIT[0]} return $R(x); }}",
                             f"async fn hold<'a>(x: $P) -> i32 {{ {WAIT[1]} $R(x) }}"),
                  ("auto task = hold($O);", "let task = hold($O);")),
            tasks("object", (f"async int hold<lifetime a>($H(a) x) {{ {WAIT[0]} return read(x); }}",
                             f"async fn hold<'a>(x: $H(a)) -> i32 {{ {WAIT[1]} read(&x) }}"),
                  ("auto task = hold($M($O;_));", "let task = hold($M($O;_));")),
            tasks("exclusive", (f"async int hold<lifetime a>($X x) {{ {WAIT[0]} $S(x) return $D(x); }}",
                                f"async fn hold<'a>(x: $X) -> i32 {{ {WAIT[1]} $S(x) $D(x) }}"),
                  ("auto task = hold($W);", "let task = hold($W);"), holders=ONE)),
              approximate="a Rust future starts later and may be dropped"),
    ))

# Control flow --------------------------------------------------------------------

def flow(name: str, store: tuple[str, str], functions: tuple[str, str] = ("", ""),
         whole: Pair | None = UNUSED, **options) -> Route:
    """`c` borrows the second owner, and then the store decides what it borrows."""
    return variant(name, T(*functions), T("mut $H(_) c = $M($V;_);", "let mut c = $M($V;_);"),
                   T(*store), Pair("read(c)", "read(&c)"), whole, assigns=True, **options)


def inside(name: str, body: tuple[str, str], never: bool, twin: str) -> Route:
    """The program changes the owner itself, at a point where that is right or wrong."""
    return flow(name, body, whole=None, repeatable=False, inner=True, never=never, owners=("int",),
                twin=f"flow_order.{twin}" if never else "")


COUNT = ("for (mut int i = 0; i < 2; ++i) {", "for i in 0..2 {")
PICK = ("enum class Side { left, right };\nSide side() { return Side::right; }",
        "enum Side { Left, Right }\nfn side() -> Side { Side::Right }")


def picks_element(name: str, last: tuple[str, str], never: bool) -> Route:
    return variant(name, T(
        "$H(a) pick<lifetime a>($P x, $P y) {\n  " + ("$L\n  " if never else "")
        + f"if (yes()) {{ return $M(x;a); }}\n  return {last[0]};\n}}",
        "fn pick<'a>(x: $P, y: $P) -> $H(a) {\n  " + ("$L\n  " if never else "")
        + f"if yes() {{ return $M(x;a); }}\n  {last[1]}\n}}"),
        vector("$H(_)"), T("out.push_back(pick($O, $V));", "out.push(pick($O, $V));"), FIRST, OUT,
        never=never, inner=never, second="" if never else "keeps", twin="flow.early_return")


FLOW = Group(
    "Branches, loops, `break`, `continue` and early returns are the same. A `for (;;)` is a "
    "`loop`; a `while (true)` could end at its condition, in both. A borrow that is assigned again no longer holds the first owner.", (
        Shape("flow", (
            flow("both_arms", ("if (yes()) { c = $M($O;_); } else { c = $M($V;_); }",
                               "if yes() { c = $M($O;_); } else { c = $M($V;_); }"), second="replaces"),
            flow("conditional", ("c = $M(yes() ? $O : $V;_);",
                                 "c = $M(if yes() { $O } else { $V };_);"), second="replaces",
                 owners=("string",)),  # of references, GTI selects the value
            flow("while_break", ("while (true) { c = $M($O;_); if (yes()) { break; } }",
                                 "while true { c = $M($O;_); if yes() { break; } }"), second="replaces"),
            flow("continued", (COUNT[0] + " if (i == 1) { continue; } c = $M($O;_); }",
                               COUNT[1] + " if i == 1 { continue; } c = $M($O;_); }")),
            flow("switched", ("switch (side()) { case Side::left: c = $M($V;_); break; "
                              "case Side::right: c = $M($O;_); break; }",
                              "match side() { Side::Left => c = $M($V;_), Side::Right => c = $M($O;_) }"),
                 PICK, second="replaces"),
            flow("overwritten", ("c = $M($O;_);\n  c = $M($V;_);", "c = $M($O;_);\n  c = $M($V;_);"),
                 second="replaces"),
            picks_element("early_return", ("$M(y;a)", "$M(y;a)"), never=False),
            picks_element("early_return_local", ("$M($l;a)", "$M($l;a)"), never=True))),
        Shape("flow_order", (
            # The borrow of the last round is read before the owner changes, or after.
            inside("carried_read_first",
                   (COUNT[0] + "\n  if (i == 1) { [[discard]] read(c); }\n  o = 1;\n  c = $M($O;_);\n  }",
                    COUNT[1] + "\n  if i == 1 { read(&c); }\n  o = 1;\n  c = $M($O;_);\n  }"),
                   False, "carried_read_last"),
            inside("carried_read_last",
                   (COUNT[0] + "\n  o = 1;\n  if (i == 1) { [[discard]] read(c); }\n  c = $M($O;_);\n  }",
                    COUNT[1] + "\n  o = 1;\n  if i == 1 { read(&c); }\n  c = $M($O;_);\n  }"),
                   True, "carried_read_first"),
            # The owner changes on the path that does not read the borrow again, or that does.
            inside("other_path",
                   ("c = $M($O;_);\n  if (yes()) { [[discard]] read(c); } else { o = 1; }\n  c = $M($V;_);",
                    "c = $M($O;_);\n  if yes() { read(&c); } else { o = 1; }\n  c = $M($V;_);"),
                   False, "same_path"),
            inside("same_path",
                   ("c = $M($O;_);\n  if (yes()) { [[discard]] read(c); } else { o = 1; }",
                    "c = $M($O;_);\n  if yes() { read(&c); } else { o = 1; }"),
                   True, "other_path"),
            inside("changed_then_left",
                   ("for (;;) { c = $M($O;_); if (yes()) { break; } o = 1; }",
                    "loop { c = $M($O;_); if yes() { break; } o = 1; }"), False, "left_then_changed"),
            inside("changed_in_while",
                   ("while (true) { c = $M($O;_); if (yes()) { break; } o = 1; }",
                    "while true { c = $M($O;_); if yes() { break; } o = 1; }"), True, "changed_then_left"),
            inside("left_then_changed",
                   ("for (;;) { c = $M($O;_); if (yes()) { o = 1; break; } }",
                    "loop { c = $M($O;_); if yes() { o = 1; break; } }"), True, "changed_then_left"))),
    ))

# Other constructs ----------------------------------------------------------------

LIST = vector("$H(_)")
PARCEL = ("class Parcel<lifetime a> {\n  mut $H(a) item;\npublic:\n  Parcel(mut $H(a) item) : item(std::move(item)) {}\n"
        "  $H(a) take() && { return std::move(this.item); }\n"
        "  static $H(a) of($P x) { return $M(x;a); }\n};",
        "struct Parcel<'a> { item: $H(a) }\nimpl<'a> Parcel<'a> {\n  fn new(item: $H(a)) -> Self { Parcel { item } }\n"
        "  fn take(self) -> $H(a) { self.item }\n  fn of(x: $P) -> $H(a) { $M(x;a) }\n}")
ELEMENT_BAG = ("class Bag<lifetime a> {\npublic:\n  mut std::vector<$H(a)> items{};\n  Bag() = default;\n"
       "  void operator+=(mut $H(a) x) mut { this.items.push_back(std::move(x)); }\n"
       "  $H(a)&<this> operator*() { return this.items[0u64]; }\n};",
       "struct Bag<'a> { items: Vec<$H(a)> }\n"
       "impl<'a> std::ops::AddAssign<$H(a)> for Bag<'a> { fn add_assign(&mut self, x: $H(a)) { self.items.push(x); } }\n"
       "impl<'a> std::ops::Deref for Bag<'a> { type Target = $H(a); fn deref(&self) -> &$H(a) { &self.items[0] } }")


def stored(name: str, functions: tuple[str, str], store: tuple[str, str], **options) -> Route:
    return variant(name, T(*functions), LIST, T(*store), FIRST, OUT, **options)


def named(name: str, store: tuple[str, str], read: tuple[str, str],
          functions: tuple[str, str] = ("", ""), **options) -> Route:
    return variant(name, T(*functions), NONE, T(*store), Pair(*read), repeatable=False, **options)


OTHERS = Group(
    "A capture with an initializer is a local and a `move` closure. A parameter pack is as "
    "many type parameters. An iterator is `iter()`, and a span a slice.", (
        Shape("construct", (
            stored("consumed", PARCEL, ("out.push_back(Parcel<_>($M($O;_)).take());",
                                      "out.push(Parcel::new($M($O;_)).take());")),
            stored("static_method", PARCEL, ("out.push_back(Parcel<_>::of($O));", "out.push(Parcel::of($O));")),
            stored("parameter_pack",
                   ("T first_of<T, Rest...>(T first, Rest... rest) { return first; }",
                    "fn first_of<T, R, S>(first: T, _: R, _: S) -> T { first }"),
                   ("out.push_back(first_of($M($O;_), 1, true));", "out.push(first_of($M($O;_), 1, true));"),
                   holders=COPYABLE),
            stored("constexpr_function",
                   ("constexpr $P same<lifetime a>($P x) { return x; }", "const fn same<'a>(x: $P) -> $P { x }"),
                   ("out.push_back($M(same($O);_));", "out.push($M(same($O);_));")),
            named("auto_reference", ("$H(_) c = $M($O;_);\n  auto& r = c;", "let c = $M($O;_);\n  let r = &c;"),
                  ("read(r)", "read(r)")),
            named("array", ("$H(_) items[2] = {$M($O;_), $M($V;_)};", "let items = [$M($O;_), $M($V;_)];"),
                  ("read(items[0])", "read(&items[0])"), second="replaces"),
            named("compound_operator", ("mut Bag<_> bag{};\n  bag += $M($O;_);",
                                        "let mut bag = Bag { items: Vec::new() };\n  bag += $M($O;_);"),
                  ("read(*bag)", "read(&*bag)"), ELEMENT_BAG),
            named("iterator", ("mut std::vector<$H(_)> out{};\n  out.push_back($M($O;_));\n  auto it = out.begin();",
                               "let mut out = Vec::new();\n  out.push($M($O;_));\n  let mut it = out.iter();"),
                  ("read(*it)", "read(it.next().unwrap())")),
            named("span", ("mut std::vector<$H(_)> out{};\n  out.push_back($M($O;_));\n  auto part = out.as_span();",
                           "let mut out = Vec::new();\n  out.push($M($O;_));\n  let part = &out[..];"),
                  ("read(part[0u64])", "read(&part[0])"), imports=("std.span",)))),
        Shape("initialized_capture", (
            named("lambda", ("auto call = [c = $M($O;_)]() -> int { return read(c); };",
                                  "let c = $M($O;_);\n  let call = move || read(&c);"), ("call()", "call()")),
            # One capture by value and one by reference.
            variant("mixed", NONE, NONE,
                    T("$H(_) d = $M($V;_);\n  auto call = [c = $M($O;_), &d]() -> int { "
                      "[[discard]] read(d); return read(c); };",
                      "let d = $M($V;_);\n  let (c, e) = ($M($O;_), &d);\n"
                      "  let call = move || { read(e); read(&c) };"),
                    Pair("call()", "call()"), None, repeatable=False, second="keeps"))),
    ))

# Results through a holder that ends -----------------------------------------------

def ending(where: str, destructor: str, result: str, depth: int = 1, form: str = "") -> Route:
    """A function returns what a holder reaches, and the holder ends in the same step.

    `where` the holder is: a local, a parameter or a temporary. A destructor counts as
    writing through a `mut` reference, whatever it does (LC-8). `copied` returns a read-only
    reference that the holder keeps, so no destructor matters. With `kept` no function returns
    it: the holder is a temporary of the statement in `main` that keeps the result.
    """
    copied, temporary = result == "copied", where == "temporary"
    outer = "Outer" if depth == 2 else "Guard"
    path = ".inner.owner" if depth == 2 else ".owner"

    def functions(c: Context) -> Pair:
        def text(rust: int) -> str:
            place = (("Guard<a>(x)", "Guard::new(x)") if depth == 1 else ("Outer<a>(x)", "Outer::new(x)")
                     )[rust] if temporary else "g"
            place += path
            leaf = place if copied else c.owner.leaf.shared[rust].replace("{}", place)
            value = (place if not rust else f"&mut *{place}") if result == "mut" else (
                c.make(leaf, "a")[rust] if result == "object" else leaf)
            kind = {"mut": "$X", "object": "$H(a)"}.get(result, "$P")
            if not form or form == "kept":
                body = f"return {value};"
            elif form == "switch":
                body = (f"switch (side()) {{\n    case Side::left: return {value};\n"
                        f"    case Side::right: break;\n  }}\n  return {value};" if not rust else
                        f"match side() {{ Side::Left => return {value}, Side::Right => {{}} }}\n  {value}")
            elif form == "ternary":  # of references, GTI selects the value
                body = (f"return yes() ? {value} : {value};" if not rust else
                        f"if yes() {{ {value} }} else {{ {value} }}")
            else:
                body = (f"if (yes()) {{ return {value}; }}\n  return {value};" if not rust else
                        f"if yes() {{ return {value}; }}\n  {value}")
            field = "$P" if copied else "$X"
            act = "" if destructor == "none" else (
                "$S(@.owner)" if destructor == "writes" else
                ("int n = ", "let n = ")[rust] + ("$R(@.owner)" if copied else "$D(@.owner)") + ";")
            act = act.replace("@", ("this", "self")[rust])
            if rust:
                made = (f"struct Guard<'a> {{ owner: {field} }}\n"
                        f"impl<'a> Guard<'a> {{ fn new(owner: {field}) -> Self {{ Guard {{ owner }} }} }}\n"
                        + (f"impl<'a> Drop for Guard<'a> {{ fn drop(&mut self) {{ {act} }} }}\n" if act else "")
                        + (f"struct Outer<'a> {{ inner: Guard<'a> }}\nimpl<'a> Outer<'a> {{ "
                           f"fn new(x: {field}) -> Self {{ Outer {{ inner: Guard::new(x) }} }} }}\n"
                           if depth == 2 else ""))
                taken = f"mut g: {outer}<'a>" if where == "parameter" else f"x: {field}"
                first = f"  let mut g = {outer}::new(x);\n" if where == "local" else ""
                same = f"fn same<'a>(x: {kind}) -> {kind} {{ x }}"
                return made + (same if form == "kept" else
                               f"fn escape<'a>({taken}) -> {kind} {{\n{first}  {body}\n}}")
            made = (f"class Guard<lifetime a> {{\npublic:\n  {field} owner;\n"
                    f"  Guard({field} owner) : owner(owner) {{}}\n"
                    + (f"  ~Guard() {{ {act} }}\n" if act else "") + "};\n"
                    + (f"class Outer<lifetime a> {{\npublic:\n  mut Guard<a> inner;\n"
                       f"  Outer({field} x) : inner(Guard<a>(x)) {{}}\n}};\n" if depth == 2 else ""))
            taken = f"mut {outer}<a> g" if where == "parameter" else f"{field} x"
            first = f"  mut {outer}<a> g = {outer}<a>(x);\n" if where == "local" else ""
            same = f"{kind} same<lifetime a>({kind} x) {{ return x; }}"
            return made + (same if form == "kept" else
                           f"{kind} escape<lifetime a>({taken}) {{\n{first}  {body}\n}}")

        imports = PICK if form == "switch" else ("", "")
        return T(*(f"{pick}\n{text(rust)}" if pick else text(rust)
                   for rust, pick in enumerate(imports)))(c)

    def store(c: Context) -> Pair:
        def text(rust: int) -> str:
            borrow = "$O" if copied else "$W"
            holder = (f"{outer}<_>({borrow})", f"{outer}::new({borrow})")[rust]
            if form == "kept":
                place = holder + path
                value = ("&mut *" * rust + place) if result == "mut" else (
                    c.owner.leaf.shared[rust].replace("{}", place))
                call = f"same({value})"
            else:
                call = f"escape({holder if where == 'parameter' else borrow})"
            kind = {"mut": "$Z", "object": "$H(_)"}.get(result, "$E")
            return f"let r = {call};" if rust else f"{kind} r = {call};"
        return T(text(0), text(1))(c)

    def named(kind: str) -> str:
        return "_".join(filter(None, (where, kind, result, "deep" * (depth == 2), form)))

    wrong = destructor != "none" and not copied
    read = {"mut": Pair("$D(r)", "$D(r)"), "object": Pair("read(r)", "read(&r)")}.get(
        result, Pair("$R(r)", "$R(r)"))
    return variant(named(destructor), functions, NONE, store, T(*read), repeatable=False,
                   exclusive=not copied, never=wrong, inner=wrong,
                   holders=() if result == "object" else ONE,
                   owners=("string",) if form == "ternary" else (),
                   twin=f"ending_holder.{named('none')}" if wrong else "")


def quiet_member(reach: str, length: int, writes: bool) -> Route:
    """A function returns what a member of a local reaches; the local's destructor writes there.

    The member's own class has no destructor, so a check that only asks that class misses it.
    `length` is how many members the path has before the reference. The last one is reached
    directly, in its base, in an array, through a local reference or in a payload. The last
    two borrow the local itself, so they are wrong without a destructor too.
    """
    middle = ".mid" * (length - 1)
    member = {"element": ".cells", "payload": ".cell"}.get(reach, ".quiet")
    item = {"element": Pair("mut std::array<Cell<a>, 1> cells;", "cells: [Cell<'a>; 1]"),
            "payload": Pair("mut Slot<a> cell;", "cell: Slot<'a>")}.get(
                reach, Pair("mut Cell<a> quiet;", "quiet: Cell<'a>"))
    made = {"element": Pair("cells(std::array<Cell<a>, 1>({Cell<a>(x)}))", "cells: [Cell::new(x)]"),
            "payload": Pair("cell(Slot<a>::some(Cell<a>(x)))", "cell: Slot::Some(Cell::new(x))")}.get(
                reach, Pair("quiet(Cell<a>(x))", "quiet: Cell::new(x)"))
    owner = ".base.owner" if reach == "base" else ".owner"

    def functions(c: Context) -> Pair:
        def leaf(rust: int, place: str) -> str:
            return c.owner.leaf.shared[rust].replace("{}", place)

        gti = "class Cell<lifetime a> {\npublic:\n  $X owner;\n  Cell($X x) : owner(x) {}\n};\n"
        rust = "struct Cell<'a> { owner: $X }\nimpl<'a> Cell<'a> { fn new(x: $X) -> Self { Cell { owner: x } } }\n"
        if reach == "base":
            gti = (gti.replace("Cell", "Root") + "class Cell<lifetime a> : public Root<a> {\npublic:\n"
                   "  Cell($X x) : Root<a>(x) {}\n};\n")
            rust = (rust.replace("Cell", "Root") + "struct Cell<'a> { base: Root<'a> }\n"
                    "impl<'a> Cell<'a> { fn new(x: $X) -> Self { Cell { base: Root::new(x) } } }\n")
        if reach == "payload":
            gti += "enum Slot<lifetime a> { none, some(Cell<a> cell) };\n"
            rust += "enum Slot<'a> { None, Some(Cell<'a>) }\n"
        place = Pair(f"{middle}{member}" + ("[0u64]" if reach == "element" else ""),
                     f"{middle}{member}" + ("[0]" if reach == "element" else ""))
        act = Pair(f"$S(this{place.gti}.owner);", f"$S(self{place.rust}{owner});") if reach != "payload" else Pair(
            f"switch (this{place.gti}) {{\n    case Slot::some(mut auto& cell): $S(cell.owner); break;\n"
            "    case Slot::none: break;\n  }",
            f"if let Slot::Some(cell) = &mut self{place.rust} {{ $S(cell.owner); }}")
        names = ["Late", "Middle", "Inner"][:length]
        for i in reversed(range(length)):
            name, last = names[i], i == length - 1
            field = item if last else Pair(f"mut {names[i + 1]}<a> mid;", f"mid: {names[i + 1]}<'a>")
            start = made if last else Pair(f"mid({names[i + 1]}<a>(x))", f"mid: {names[i + 1]}::new(x)")
            drop = writes and i == 0
            gti += (f"class {name}<lifetime a> {{\npublic:\n  {field.gti}\n  {name}($X x) : {start.gti} {{}}\n"
                    + (f"  ~{name}() {{ {act.gti} }}\n" if drop else "") + "};\n")
            rust += (f"struct {name}<'a> {{ {field.rust} }}\n"
                     f"impl<'a> {name}<'a> {{ fn new(x: $X) -> Self {{ {name} {{ {start.rust} }} }} }}\n"
                     + (f"impl<'a> Drop for {name}<'a> {{ fn drop(&mut self) {{ {act.rust} }} }}\n" if drop else ""))
        body = Pair(f"return {leaf(0, f'late{place.gti}.owner')};", leaf(1, f"late{place.rust}{owner}"))
        if reach == "reference":
            body = Pair(f"mut Cell<_>& cell = late{place.gti};\n  return {leaf(0, 'cell.owner')};",
                        f"let cell = &mut late{place.rust};\n  {leaf(1, 'cell.owner')}")
        elif reach == "payload":
            body = Pair(f"switch (late{place.gti}) {{\n    case Slot::some(mut auto& cell): return {leaf(0, 'cell.owner')};\n"
                        "    case Slot::none: break;\n  }\n  std::panic(\"no value\");",
                        f"match &mut late{place.rust} {{ Slot::Some(cell) => {leaf(1, 'cell.owner')}, Slot::None => panic!() }}")
        return T(f"{gti}$P escape<lifetime a>($X x) {{\n  mut Late<_> late = Late<_>(x);\n  {body.gti}\n}}",
                 f"{rust}fn escape<'a>(x: $X) -> $P {{\n  let mut late = Late::new(x);\n  {body.rust}\n}}")(c)

    never = writes or reach in ("reference", "payload")
    return variant(f"{reach}_{length}" + "_writes" * writes, functions, NONE, T("$E r = escape($W);", "let r = escape($W);"),
                   T("$R(r)", "$R(r)"), repeatable=False, exclusive=True, holders=ONE, never=never, inner=never,
                   imports={"element": ("std.array",), "payload": ("std.panic",)}.get(reach, ()),
                   twin=f"quiet_member.{'direct' if reach in ('reference', 'payload') else reach}_{length}"
                   if never else "")


HOLDER_IS, KEEPS_ROUTE = ("local", "parameter", "temporary"), ("shared", "mut", "object")
ENDINGS = Group(
    "The holder is a struct, its destructor `Drop`. rustc rejects every borrow through a `mut` "
    "reference of a value with `Drop`, and so does LC-8.", (
        Shape("quiet_member", tuple(
            quiet_member(reach, length, writes) for length in (1, 2, 3) for writes in (False, True)
            for reach in ("direct", "base", "element", "reference", "payload"))),
        Shape("ending_holder", (
            *(ending(where, how, result) for where in HOLDER_IS for result in KEEPS_ROUTE
              for how in ("none", "reads", "writes")),
            *(ending(where, how, result, 2) for where in HOLDER_IS for result in ("shared", "mut")
              for how in ("none", "writes")),
            *(ending(where, how, KEEPS_ROUTE[(i + j) % 3], 1, form) for i, where in enumerate(HOLDER_IS)
              for j, form in enumerate(("conditional", "switch")) for how in ("none", "writes")),
            *(ending(where, how, "shared", 1, "ternary") for where in HOLDER_IS
              for how in ("none", "writes")),
            *(ending("temporary", how, result, 1, "kept") for result in ("shared", "mut")
              for how in ("none", "reads", "writes")),
            *(ending(where, how, "copied") for where in HOLDER_IS for how in ("none", "reads")))),
    ))

# Places that no other shape borrows -----------------------------------------------

def order(name: str, functions: tuple[str, str], make: tuple[str, str], use: tuple[str, str],
          change: tuple[str, str], **options) -> tuple[Route, Route]:
    """`make` borrows a place of a local, `use` reads the borrow, `change` changes the place.

    One route reads before the change, the other one after it.
    """
    def one(late: bool) -> Route:
        first = [f"{make[rust]}\n  " + (change[rust] if late else
                                        ("int n = ", "let n = ")[rust] + use[rust] + ";\n  "
                                        + change[rust]) for rust in (0, 1)]
        return variant(f"{name}_read_{'last' if late else 'first'}", T(*functions), NONE, T(*first),
                       Pair(*use) if late else Pair("n", "n"), repeatable=False, inner=True,
                       never=late, owners=("int",), holders=ONE,
                       twin=f"places.{name}_read_first" if late else "", **options)
    return one(False), one(True)


NOTHING = ("", "")
PAY = ("enum class Pay { none, some(int value) };", "enum Pay { None, Some(i32) }")
EMPTY = ("e = Pay::none;", "e = Pay::None;")
BOX = ("struct Box {\n  mut int n;\n  Box(int n) : n(n) {}\n};\n"
       "class Lens<lifetime a> {\n  Box&<a> box;\npublic:\n  Lens(Box&<a> box) : box(box) {}\n"
       "  int&<a> part() { return this.box.n; }\n  int&<this> held() { return this.box.n; }\n"
       "  Box&<a> whole() { return this.box; }\n};\n"
       "class Rim<lifetime a> {\n  Lens<a> lens;\npublic:\n  Rim(Lens<a> lens) : lens(lens) {}\n"
       "  int&<a> part() { return this.lens.part(); }\n};",
       "struct Box { n: i32 }\n#[derive(Clone, Copy)]\nstruct Lens<'a> { r#box: &'a Box }\nimpl<'a> Lens<'a> {\n"
       "  fn part(&self) -> &'a i32 { &self.r#box.n }\n  fn held(&self) -> &i32 { &self.r#box.n }\n"
       "  fn whole(&self) -> &'a Box { self.r#box }\n}\n"
       "struct Rim<'a> { lens: Lens<'a> }\nimpl<'a> Rim<'a> { fn part(&self) -> &'a i32 { self.lens.part() } }")
MADE_ROUTE = ("mut Box b = Box(1);", "let mut b = Box { n: 1 };")
CHANGED = ("b.n = 2;", "b.n = 2;")
KEEP_MUT = ("class Edit<lifetime a> {\npublic:\n  mut int&<a> to;\n  Edit(mut int&<a> to) : to(to) {}\n"
            "  mut int& ref() mut { return this.to; }\n  int& look() { return this.to; }\n};",
            "struct Edit<'a> { to: &'a mut i32 }\nimpl<'a> Edit<'a> {\n"
            "  fn r(&mut self) -> &mut i32 { self.to }\n  fn look(&self) -> &i32 { self.to }\n}")

def in_method(name: str, body: tuple[str, str], change: tuple[str, str], use: tuple[str, str],
              shape: str = "in_object") -> tuple[Route, Route]:
    """`body` borrows in a method of the object that owns the place. Then as in `order`."""
    def one(late: bool) -> Route:
        lines = [" ".join((body[rust], change[rust], f"return {use[rust]};") if late else
                          (body[rust], ("int n = ", "let n = ")[rust] + use[rust] + ";", change[rust],
                           "return n;")) for rust in (0, 1)]
        return variant(f"{name}_read_{'last' if late else 'first'}", T(
            "struct Cell {\n  mut int n = 1;\n  Cell() = default;\n};\n"
            "int same<lifetime a>(int&<a> x, int y) { return x; }\n"
            "int both(mut int& x, mut int& y) { x = 1; y = 1; return x; }\n"
            "class Store {\n  mut int n = 1;\n  mut int m = 1;\n  mut Cell cell{};\n"
            "  mut std::vector<Cell> cells{};\n  mut std::vector<int> list{};\npublic:\n"
            "  Store() { this.cells.push_back(Cell()); this.list.push_back(1); }\n"
            "  int& part() { return this.n; }\n  mut int& part_mut() mut { return this.n; }\n"
            f"  int go() mut {{ {lines[0]} }}\n}};",
            "struct Cell { n: i32 }\nfn same(x: &i32, y: i32) -> i32 { *x }\n"
            "fn both(x: &mut i32, y: &mut i32) -> i32 { *x = 1; *y = 1; *x }\n"
            "struct Store { n: i32, m: i32, cell: Cell, cells: Vec<Cell>, list: Vec<i32> }\n"
            "impl Store {\n  fn new() -> Self { Store { n: 1, m: 1, cell: Cell { n: 1 }, "
            "cells: vec![Cell { n: 1 }], list: vec![1] } }\n"
            "  fn part(&self) -> &i32 { &self.n }\n  fn part_mut(&mut self) -> &mut i32 { &mut self.n }\n"
            f"  fn go(&mut self) -> i32 {{ {lines[1]} }}\n}}"), NONE,
            T("mut Store store{};\n  int n = store.go();", "let mut store = Store::new();\n  let n = store.go();"),
            Pair("n", "n"), repeatable=False, inner=True, never=late, owners=("int",), holders=ONE,
            twin=f"{shape}.{name}_read_first" if late else "")
    return one(False), one(True)


IN_OBJECT = Shape("in_object", (
    *in_method("field", ("int& r = this.n;", "let r = &self.n;"), ("this.n = 2;", "self.n = 2;"), ("r", "*r")),
    *in_method("field_mut", ("mut int& r = this.n;", "let r = &mut self.n;"), ("this.n = 2;", "self.n = 2;"),
               ("r", "*r")),
    *in_method("deep_field", ("int& r = this.cell.n;", "let r = &self.cell.n;"),
               ("this.cell = Cell();", "self.cell = Cell { n: 1 };"), ("r", "*r")),
    *in_method("whole_field", ("Cell& r = this.cell;", "let r = &self.cell;"),
               ("this.cell.n = 2;", "self.cell.n = 2;"), ("r.n", "r.n")),
    *in_method("element", ("int& r = this.cells[0u64].n;", "let r = &self.cells[0].n;"),
               ("this.cells.clear();", "self.cells.clear();"), ("r", "*r")),
    *in_method("own_method", ("int& r = this.part();", "let r = self.part();"), ("this.n = 2;", "self.n = 2;"),
               ("r", "*r")),
    *in_method("own_mut_method", ("mut int& r = this.part_mut();", "let r = self.part_mut();"),
               ("this.m = 2;", "self.m = 2;"), ("r", "*r")),
    *in_method("own_loop", ("mut int sum = 0; for (auto& x : this.list) { sum += x; }",
                            "let mut sum = 0; for x in &self.list { sum += *x; }"),
               ("this.list.clear();", "self.list.clear();"), ("sum", "sum"))[:1],
    variant("arguments_apart", *(lambda pair: (pair.functions, pair.before))(in_method(
        "x", ("int r = both(this.n, this.m);", "let r = both(&mut self.n, &mut self.m);"), ("", ""),
        ("r", "r"))[0]), T("mut Store store{};\n  int n = store.go();",
                           "let mut store = Store::new();\n  let n = store.go();"),
        Pair("n", "n"), repeatable=False, inner=True, owners=("int",), holders=ONE),
    variant("arguments_same", *(lambda pair: (pair.functions, pair.before))(in_method(
        "x", ("int r = both(this.n, this.n);", "let r = both(&mut self.n, &mut self.n);"), ("", ""),
        ("r", "r"))[0]), T("mut Store store{};\n  int n = store.go();",
                           "let mut store = Store::new();\n  let n = store.go();"),
        Pair("n", "n"), repeatable=False, inner=True, never=True, owners=("int",), holders=ONE,
        twin="in_object.arguments_apart")))

# Failures, moves and recursion ----------------------------------------------------------

MAY_FAIL = ("void may_fail() { if (!yes()) { std::panic(\"no\"); } }", 'fn may_fail() { if !yes() { panic!("no"); } }')
READING = guard("this.seen = read(this.item);", "self.seen = read(&self.item);")


def panics(name: str, kept: str, never: bool) -> Route:
    """A function stores a borrow of `kept` and never returns."""
    return variant(name, T(
        f"void leave<lifetime a>(mut $H(a)& to, $P x) {{\n  $L\n  to = $M({kept};a);\n  std::panic(\"no\");\n}}",
        f"fn leave<'a>(to: &mut $H(a), x: $P) {{\n  $L\n  *to = $M({kept};a);\n  panic!(\"no\")\n}}"),
        T("mut $H(_) c = $M($V;_);", "let mut c = $M($V;_);"),
        T("if (!yes()) { leave(c, $O); }", "if !yes() { leave(&mut c, $O); }"),
        Pair("read(c)", "read(&c)"), None, repeatable=False, never=never, inner=True,
        assigns=True, twin="failures.leaves" if never else "", imports=("std.panic",))


def fails(name: str) -> Route:
    """A guard borrows a local for a while. Its destructor runs if a call fails meanwhile.

    Only the way out by a failure is wrong. The local has a destructor, because rustc does not
    end the others there. Without `may_fail` the program is still wrong: the destructor that
    the first assignment runs can fail as well.
    """
    return variant(name, T(*(f"{a}\n{b}" for a, b in zip(READING, MAY_FAIL))),
                   T("mut Guard<_> guard{$M($V;_)};", "let mut guard = Guard::new($M($V;_));"),
                   T("$H(_) later = $M($V;_);\n  {\n    $L\n    guard = Guard<_>($M($l;_));\n    "
                     "may_fail();\n    guard = Guard<_>(std::move(later));\n  }",
                     "let later = $M($V;_);\n  {\n    $L\n    guard = Guard { item: $M($l;_), seen: 0 };\n    "
                     "may_fail();\n    guard = Guard { item: later, seen: 0 };\n  }"),
                   Pair("read(guard.item)", "read(&guard.item)"), None, repeatable=False,
                   never=True, inner=True, assigns=True, owners=("string",),
                   twin="failures.moved_away", imports=("std.panic",))


def gone(name: str, move: tuple[str, str], late: bool) -> Route:
    """A guard whose destructor reads the borrow is moved away before the owner changes."""
    sink = ("void sink<lifetime a>(Guard<a> guard) {}", "fn sink<'a>(guard: Guard<'a>) {}")
    return variant(name, T(*(f"{a}\n{b}" for a, b in zip(READING, sink))), NONE,
                   T("mut Guard<_> guard{$M($O;_)};\n  " + move[0] + "\n  o = 1;",
                     "let mut guard = Guard::new($M($O;_));\n  " + move[1] + "\n  o = 1;"),
                   Pair("1", "1"), None, repeatable=False, never=late, inner=True, owners=("int",),
                   twin="failures.moved_away" if late else "")


FAILURES = Group(
    "`std::panic` is `panic!`. Both run the destructors on the way out.", (
        Shape("failures", (
            panics("leaves", "x", False), panics("leaves_with_local", "$l", True),
            fails("a_call_can_fail"),
            gone("moved_away", ("sink(std::move(guard));", "sink(guard);"), False),
            gone("maybe_moved_away", ("if (yes()) { sink(std::move(guard)); }", "if yes() { sink(guard); }"), True))),
        Shape("recursion", (
            variant("in_turn", T(
                "void pass(mut std::vector<$H(e)>& out, $E x, int left);\n"
                "void keep(mut std::vector<$H(e)>& out, $E x, int left) { pass(out, x, left - 1); }\n"
                "void pass(mut std::vector<$H(e)>& out, $E x, int left) {\n"
                "  if (left > 0) { keep(out, x, left); return; }\n  out.push_back($M(x;_));\n}",
                "fn keep<'a>(out: &mut Vec<$H(a)>, x: $P, left: i32) { pass(out, x, left - 1) }\n"
                "fn pass<'a>(out: &mut Vec<$H(a)>, x: $P, left: i32) {\n"
                "  if left > 0 { keep(out, x, left); return; }\n  out.push($M(x;a));\n}"),
                vector("$H(_)"), T("keep(out, $O, 3);", "keep(&mut out, $O, 3);"), FIRST, OUT),
            # What the second list keeps shows only once the first list's relation is known.
            variant("swapped", T(
                "void keep(mut std::vector<$H(e)>& one, mut std::vector<$H(e)>& two, $E x, int left) {\n"
                "  if (left > 0) { keep(two, one, x, left - 1); return; }\n  one.push_back($M(x;_));\n}",
                "fn keep<'a>(one: &mut Vec<$H(a)>, two: &mut Vec<$H(a)>, x: $P, left: i32) {\n"
                "  if left > 0 { keep(two, one, x, left - 1); return; }\n  one.push($M(x;a));\n}"),
                T("mut std::vector<$H(_)> spare{};\n  mut std::vector<$H(_)> out{};",
                  "let mut spare = Vec::new();\n  let mut out = Vec::new();"),
                T("keep(spare, out, $O, 1);", "keep(&mut spare, &mut out, $O, 1);"), FIRST, OUT))),
    ))

PLACES = Group(
    "A payload that a `switch` binds by reference is `ref` in a pattern. An array element with a "
    "constant index is a place in both languages.", (
        Shape("places", (
            *(variant(f"payload_{end}", T(*PAY), NONE, T(
                "mut Pay e = Pay::some(1);\n  mut int n = 0;\n  switch (e) {\n    case Pay::some(auto& v): "
                + ("e = Pay::none; n = v;" if late else "n = v; e = Pay::none;")
                + " break;\n    case Pay::none: break;\n  }",
                "let mut e = Pay::Some(1);\n  let mut n = 0;\n  match &e {\n    Pay::Some(v) => { "
                + ("e = Pay::None; n = *v;" if late else "n = *v; e = Pay::None;")
                + " }\n    Pay::None => {}\n  }"), Pair("n", "n"), repeatable=False, inner=True,
                never=late, owners=("int",), holders=ONE, twin="places.payload_read_first" if late else "")
              for late, end in ((False, "read_first"), (True, "read_last"))),
            *(variant(f"mut_payload_{end}", T(*PAY), NONE, T(
                "mut Pay e = Pay::some(1);\n  switch (e) {\n    case Pay::some(mut auto& v): "
                + ("e = Pay::none; v = 2;" if late else "v = 2; e = Pay::none;")
                + " break;\n    case Pay::none: break;\n  }",
                "let mut e = Pay::Some(1);\n  match &mut e {\n    Pay::Some(v) => { "
                + ("e = Pay::None; *v = 2;" if late else "*v = 2; e = Pay::None;")
                + " }\n    Pay::None => {}\n  }"), Pair("1", "1"), repeatable=False, inner=True,
                never=late, owners=("int",), holders=ONE, twin="places.mut_payload_read_first" if late else "")
              for late, end in ((False, "read_first"), (True, "read_last"))),
            *order("payload_returned",
                   (PAY[0] + "\nint&<a> inner<lifetime a>(Pay&<a> e, int&<a> other) { switch (e) { "
                    "case Pay::some(auto& v): return v; case Pay::none: return other; } }",
                    PAY[1] + "\nfn inner<'a>(e: &'a Pay, other: &'a i32) -> &'a i32 { match e { "
                    "Pay::Some(v) => v, Pay::None => other } }"),
                   ("mut Pay e = Pay::some(1);\n  int& r = inner(e, o);",
                    "let mut e = Pay::Some(1);\n  let r = inner(&e, &o);"), ("r", "*r"), EMPTY),
            *order("array_element", NOTHING,
                   ("mut int list[2] = {1, 2};\n  int& r = list[0];", "let mut list = [1, 2];\n  let r = &list[0];"),
                   ("r", "*r"), ("list[0] = 3;", "list[0] = 3;")),
            *order("array_element_mut", NOTHING,
                   ("mut int list[2] = {1, 2};\n  mut int& r = list[0];",
                    "let mut list = [1, 2];\n  let r = &mut list[0];"),
                   ("r", "*r"), ("list[0] = 3;", "list[0] = 3;")),
            *order("array_in_object", ("struct Row {\n  mut int cells[2] = {1, 2};\n  Row() = default;\n};",
                                       "struct Row { cells: [i32; 2] }"),
                   ("mut Row row{};\n  int& r = row.cells[0];", "let mut row = Row { cells: [1, 2] };\n  let r = &row.cells[0];"),
                   ("r", "*r"), ("row.cells[0] = 3;", "row.cells[0] = 3;")),
            *order("part_behind_reference", BOX, (MADE_ROUTE[0] + "\n  int& r = Lens<_>(b).part();",
                                                  MADE_ROUTE[1] + "\n  let r = Lens { r#box: &b }.part();"),
                   ("r", "*r"), CHANGED),
            *order("part_two_deep", BOX, (MADE_ROUTE[0] + "\n  int& r = Rim<_>(Lens<_>(b)).part();",
                                          MADE_ROUTE[1] + "\n  let r = Rim { lens: Lens { r#box: &b } }.part();"),
                   ("r", "*r"), CHANGED),
            *order("part_of_whole", BOX, (MADE_ROUTE[0] + "\n  Lens<_> lens = Lens<_>(b);\n  int& r = lens.whole().n;",
                                          MADE_ROUTE[1] + "\n  let lens = Lens { r#box: &b };\n  let r = &lens.whole().n;"),
                   ("r", "*r"), CHANGED),
            *order("held_behind_reference", BOX,
                   (MADE_ROUTE[0] + "\n  Lens<_> lens = Lens<_>(b);\n  int& r = lens.held();",
                    MADE_ROUTE[1] + "\n  let lens = Lens { r#box: &b };\n  let r = lens.held();"), ("r", "*r"), CHANGED),
            *order("mut_through_method", KEEP_MUT,
                   ("mut int x = 1;\n  mut Edit<_> edit = Edit<_>(x);\n  mut int& r = edit.ref();\n  r = 1;",
                    "let mut x = 1;\n  let mut edit = Edit { to: &mut x };\n  let r = edit.r();\n  *r = 1;"),
                   ("r", "*r"), ("edit.to = 2;", "*edit.to = 2;")),
            *order("shared_through_mut", KEEP_MUT,
                   ("mut int x = 1;\n  mut Edit<_> edit = Edit<_>(x);\n  int& r = edit.look();",
                    "let mut x = 1;\n  let mut edit = Edit { to: &mut x };\n  let r = edit.look();"),
                   ("r", "*r"), ("edit.to = 2;", "*edit.to = 2;")),
            *order("pack_of_references",
                   ("int&<a> front<Args..., lifetime a>(int&<a> first, Args&... rest) { return first; }",
                    "fn front<'a, A, B>(first: &'a i32, _: &A, _: &B) -> &'a i32 { first }"),
                   ("mut int x = 1;\n  mut int y = 2;\n  int& r = front(x, y, o);",
                    "let mut x = 1;\n  let mut y = 2;\n  let r = front(&x, &y, &o);"), ("r", "*r"), ("x = 3;", "x = 3;")),
            *order("part_of_text", NOTHING,
                   ('mut std::string text = std::string("abcdefghijklmnopqrstuvwxyz0123456789");\n'
                    "  std::string_view part = text.view().substr(1u64, 30u64);",
                    'let mut text = String::from("abcdefghijklmnopqrstuvwxyz0123456789");\n  let part = &text.as_str()[1..31];'),
                   ("(part[0u64] == 'b' ? 1 : 7)", "(if part.as_bytes()[0] == b'b' { 1 } else { 7 })"),
                   ("text.clear();", "text.clear();")),
            *order("element_in_loop", ("struct Seen<lifetime a> {\n  int&<a> value;\n  Seen(int&<a> value) : value(value) {}\n};", ""),
                   ("mut std::vector<int> list{};\n  list.push_back(1);\n  mut std::vector<Seen<_>> out{};\n"
                    "  for (auto& x : list) { out.push_back(Seen<_>(x)); }",
                    "let mut list = vec![1];\n  let mut out = vec![];\n  for x in &list { out.push(x); }"),
                   ("out[0u64].value", "*out[0]"), ("list.push_back(2);", "list.push(2);")),
        )),
        IN_OBJECT,
        Shape("mut_loop", tuple(
            variant(f"while_{end}", NONE, NONE, T(
                "mut std::vector<int> list{};\n  list.push_back(1);\n  for (mut auto& x : list) { "
                + ("list.clear(); x = 2;" if late else "x = 2; list.clear(); break;") + " }",
                "let mut list = vec![1];\n  for x in &mut list { "
                + ("list.clear(); *x = 2;" if late else "*x = 2; list.clear(); break;") + " }"),
                Pair("1", "1"), repeatable=False, inner=True, never=late, owners=("int",), holders=ONE,
                twin="mut_loop.while_read_first" if late else "")
            for late, end in ((False, "read_first"), (True, "read_last")))),
    ))

# Unwritten lifetimes in a result --------------------------------------------------------------

KEEPER = ("class Keeper<lifetime a> {\npublic:\n  @T item;\n  Keeper(@T item) : item(item) {}\n%s};\n%s",
          "struct Keeper<'a> { item: @T }\nimpl<'a> Keeper<'a> {\n%s}\n%s")
LINKED = ("class Linked<lifetime a, lifetime b> {\npublic:\n  mut $H(a)&<b> item;\n"
          "  Linked(mut $H(a)&<b> item) : item(item) {}\n%s};\n%s",
          "struct Linked<'a, 'b> { item: &'b mut $H(a) }\nimpl<'a, 'b> Linked<'a, 'b> {\n%s}\n%s")


def elided(name: str, holds: str, method: tuple[str, str], function: tuple[str, str], alive: bool,
           never: bool, **options) -> Route:
    """The object that a result was taken from ends first, or lives as long as the result."""
    kind = {"object": "$H(a)", "text": "$P"}[holds]
    parts = [text.replace("@T", kind) % (inside, outside)
             for text, inside, outside in zip(KEEPER, method, function)]
    call = ("get(k)", "get(&k)") if function[0] else ("k.get()", "k.get()")
    made, taken = ("$M($O;_)", call) if holds == "object" else (
        "$O", tuple(f"$M({text};_)" for text in call))
    before, after = ("", "") if alive else ("{ ", " }")
    return variant(name, T(*parts), vector("$H(_)"), T(
        f"{before}Keeper<_> k{{{made}}}; out.push_back({taken[0]});{after}",
        f"{before}let k = Keeper {{ item: {made} }}; out.push({taken[1]});{after}"),
        FIRST, OUT, holders=COPYABLE if holds == "object" else ONE, never=never, inner=never,
        repeatable=not alive, **options)


def elided_link(name: str, method: tuple[str, str], function: tuple[str, str], never: bool,
                **options) -> Route:
    """The object is behind a `mut` reference, so its own lifetime cannot be shortened."""
    parts = [text % (inside, outside) for text, inside, outside in zip(LINKED, method, function)]
    call = ("get(l)", "get(&mut l)") if function[0] else ("l.get()", "l.get()")
    return variant(name, T(*parts), T("mut $H(_) slot = $M($V;_);", "let mut slot = $M($V;_);"), T(
        f"{{ mut Linked<_, _> l{{slot}}; {call[0]} = $M($O;_); }}",
        f"{{ let mut l = Linked {{ item: &mut slot }}; *{call[1]} = $M($O;_); }}"),
        Pair("read(slot)", "read(&slot)"), None, assigns=True, holders=COPYABLE, never=never,
        unrelated=never, **options)


ELIDED_RESULT = "a function's result with two lifetimes to choose from"


def elided_forms() -> tuple[Route, ...]:
    """Each result as a method's and a function's, unwritten and written."""
    routes = []
    for holds, *unwritten, long in (("object", "$H(e)", "$H(x)", "$H(a)"),
                                    ("text", "$E", "$x", "$P")):
        for way in ("method", "function"):
            def forms(result: tuple[str, str], written: bool, same_words: bool = False):
                if way == "method":
                    return ((f"  {result[0]} get() {{ return this.item; }}\n",
                             f"  fn get<'x>(&'x self) -> {result[1]} {{ self.item }}\n"), ("", ""))
                return (("", ""), (
                    f"{result[0]} get{'<lifetime a>' if written else ''}"
                    f"(Keeper{'<a>' if written else ''}& k) {{ return k.item; }}\n",
                    f"fn get(k: &Keeper) -> {result[0].replace('(e)', '(_)').replace('$E', '&str')} "
                    "{ k.item }\n" if same_words else
                    f"fn get<'x, 'a>(k: &'x Keeper<'a>) -> {result[1]} {{ k.item }}\n"))
            name = f"{way}_{holds}"

            def unwritten_form(suffix: str, same_words: bool = False, **more) -> Route:
                return elided(name + suffix, holds, *forms(unwritten, False, same_words),
                              alive=suffix != "_unwritten", never=suffix == "_unwritten",
                              twin="" if suffix != "_unwritten" else f"elided_result.{name}_written",
                              **more)
            routes += [
                *(unwritten_form(suffix) if way == "method" else unwritten_form(
                    suffix, difference=ELIDED_RESULT, direct=unwritten_form(suffix, True))
                  for suffix in ("_unwritten", "_unwritten_alive")),
                elided(f"{name}_written", holds, *forms((long, long), True), alive=False,
                       never=False)]
    body = ("return this.item;", "self.item")
    routes += [
        elided_link("method_mut_unwritten", (
            f"  mut $H(e)& get() mut {{ {body[0]} }}\n",
            f"  fn get(&mut self) -> &mut $H(_) {{ {body[1]} }}\n"), ("", ""), never=True,
            twin="elided_result.method_mut_written"),
        elided_link("method_mut_written", (
            f"  mut $H(a)&<this> get() mut {{ {body[0]} }}\n",
            f"  fn get(&mut self) -> &mut $H(a) {{ {body[1]} }}\n"), ("", ""), never=False),
        elided_link("function_mut_unwritten", ("", ""), (
            "mut $H(e)& get(mut Linked& l) { return l.item; }\n",
            "fn get<'x, 'a, 'b>(l: &'x mut Linked<'a, 'b>) -> &'x mut $H(x) { l.item }\n"), never=True,
            twin="elided_result.function_mut_written"),
        elided_link("function_mut_written", ("", ""), (
            "mut $H(a)&<s> get<lifetime a, lifetime b, lifetime s>(mut Linked<a, b>&<s> l) "
            "{ return l.item; }\n",
            "fn get<'x, 'a, 'b>(l: &'x mut Linked<'a, 'b>) -> &'x mut $H(a) { l.item }\n"),
            never=False)]
    return tuple(routes)


ELIDED = Group(
    "Every unwritten lifetime in a result is the elided one, as in Rust, in methods and in "
    "functions. A longer one that the body happens to return has to be written. The elided "
    "one of a function with one reference parameter is that reference'x, also if the object "
    "behind it has lifetimes of its own, where Rust asks for a written one.", (
        Shape("elided_result", elided_forms()),))


# Variance and slots ---------------------------------------------------------------------

# An owning type, a local `c` of it that holds a borrow of the owner, and an int read from it.
OWNING = {
    "vector": ("std::vector<@>", "Vec<@>", "mut std::vector<$H(_)> c{}; c.push_back($M($O;_));",
               "let mut c = Vec::new(); c.push($M($O;_));", "read(@[0u64])", "read(&@[0])"),
    "deque": ("std::deque<@>", "std::collections::VecDeque<@>",
              "mut std::deque<$H(_)> c{}; c.push_back($M($O;_));",
              "let mut c = std::collections::VecDeque::new(); c.push_back($M($O;_));",
              "read(@.front())", "read(@.front().unwrap())"),
    "queue": ("std::queue<@>", "std::collections::VecDeque<@>",
              "mut std::queue<$H(_)> c{}; c.push($M($O;_));",
              "let mut c = std::collections::VecDeque::new(); c.push_back($M($O;_));",
              "read(@.front())", "read(@.front().unwrap())"),
    "map": ("std::map<int, @>", "std::collections::BTreeMap<i32, @>",
            "mut std::map<int, $H(_)> c{}; c.insert(1, $M($O;_));",
            "let mut c = std::collections::BTreeMap::new(); c.insert(1, $M($O;_));",
            "read(@.at(1))", "read(&@[&1])"),
    "unordered_map": ("std::unordered_map<int, @>", "std::collections::HashMap<i32, @>",
                      "mut std::unordered_map<int, $H(_)> c{}; c.insert_or_assign(1, $M($O;_));",
                      "let mut c = std::collections::HashMap::new(); c.insert(1, $M($O;_));",
                      "read(@.at(1))", "read(&@[&1])"),
    "optional": ("std::optional<@>", "Option<@>",
                 "mut std::optional<$H(_)> c = std::optional<$H(_)>($M($O;_));",
                 "let mut c = Some($M($O;_));", "read(@.value())", "read(@.as_ref().unwrap())"),
    "expected": ("expected<@, int>", "Result<@, i32>", "mut expected<$H(_), int> c = $M($O;_);",
                 "let mut c: Result<$H(_), i32> = Ok($M($O;_));", "read(@.value())",
                 "read(@.as_ref().unwrap())"),
    "pair": ("std::pair<int, @>", "(i32, @)",
             "mut std::pair<int, $H(_)> c = std::pair<int, $H(_)>(3, $M($O;_));",
             "let mut c = (3, $M($O;_));", "read(@.second)", "read(&@.1)"),
    "unique_ptr": ("std::unique_ptr<@>", "Box<@>",
                   "mut std::unique_ptr<$H(_)> c = std::make_unique<$H(_)>($M($O;_));",
                   "let mut c = Box::new($M($O;_));", "read(*@)", "read(&@)"),
    "shared_ptr": ("std::shared_ptr<@>", "std::rc::Rc<@>",
                   "mut std::shared_ptr<$H(_)> c = std::make_shared<$H(_)>($M($O;_));",
                   "let mut c = std::rc::Rc::new($M($O;_));", "read(*@)", "read(&@)")}
for _same in ("list", "forward_list"):
    OWNING[_same] = tuple(text.replace("std::deque", f"std::{_same}").replace("VecDeque", "LinkedList")
                          for text in OWNING["deque"])
OWNING["forward_list"] = tuple(text.replace("push_back", "push_front")
                               for text in OWNING["forward_list"])
MODULES = {"expected": "utility", "pair": "utility", "unique_ptr": "memory", "shared_ptr": "memory"}
HINT = "$H(_) hint = $M($O;_);\n  ", "let hint = $M($O;_);\n  "


# The fault is in a function that nothing calls. `main` is the same in all.
UNCALLED = dict(repeatable=False, holders=ONE)


def uncalled(name: str, functions, imports, wrong: str = "", owners=("int", "string"),
             **more) -> Route:
    """`wrong` names the route that is right."""
    return variant(name, functions, NONE, T("$H(_) out = $M($O;_);", "let out = $M($O;_);"),
                   Pair("read(out)", "read(&out)"), None, imports=imports, owners=owners,
                   never=bool(wrong), unrelated=bool(wrong), twin=wrong, **more, **UNCALLED)


def shortened(name: str) -> tuple[Route, ...]:
    """A function returns the container with a shorter lifetime for what it holds."""
    gti, rust, begin, rust_begin, *first = OWNING[name]
    long, short = ((gti.replace("@", f"$H({r})"), rust.replace("@", f"$H({r})")) for r in "ab")
    kept = (f"class Kept<lifetime a> {{\npublic:\n  mut {long[0]} item;\n"
            f"  Kept({long[0]} item) : item(std::move(item)) {{}}\n}};\n",
            f"struct Kept<'a> {{ item: {long[1]} }}\n")

    modules = f"std.{MODULES.get(name, name)}", "std.utility"

    def function(types: tuple[str, str, str, str], hint: bool, declares=("", "")):
        extra = (", $H(a)&<b> hint", ", hint: &'b $H(a)") if hint else ("", "")
        return T(f"{declares[0]}{types[1]} shorten<lifetime a, lifetime b>({types[0]} x{extra[0]}) "
                 "{ return x; }",
                 f"{declares[1]}fn shorten<'a, 'b>(x: {types[2]}{extra[1]}) -> {types[3]} {{ x }}")

    def called(way: str, functions, call: tuple[str, str], at: str, hint: bool) -> Route:
        return variant(f"{name}_{way}", functions, NONE, T(
            (HINT[0] if hint else "") + begin + "\n  " + call[0],
            (HINT[1] if hint else "") + rust_begin + "\n  " + call[1]),
            Pair(*(text.replace("@", at) for text in first)), None, repeatable=False,
            owners=("int", "string"), holders=ONE, imports=modules)

    # `main` would have to build the container, which today's compiler often refuses.
    def alone(way: str, mark: str, rust_mark: str, outer: str, rust_outer: str, module: str = "",
              wrong: bool = True) -> Route:
        types = (f"{mark}{outer.replace('@', long[0])}&<b>", f"{mark}{outer.replace('@', short[0])}&<b>",
                 f"&'b {rust_mark}{rust_outer.replace('@', long[1])}",
                 f"&'b {rust_mark}{rust_outer.replace('@', short[1])}")
        return uncalled(f"{name}_{way}", function(types, False),
                        modules + ((f"std.{module}",) if module else ()),
                        f"container_variance.{name}_read_only_uncalled" if wrong else "")

    return (
        called("by_value", function((long[0], short[0], long[1], short[1]), True),
               ("auto out = shorten(std::move(c), hint);", "let out = shorten(c, &hint);"), "out", True),
        called("read_only", function((f"{long[0]}&<b>", f"{short[0]}&<b>", f"&'b {long[1]}",
                                      f"&'b {short[1]}"), False),
               ("auto& out = shorten(c);", "let out = shorten(&c);"), "out", False),
        called("in_class", function(("Kept<a>", "Kept<b>", "Kept<'a>", "Kept<'b>"), True, kept),
               ("Kept<_> out = shorten(Kept<_>(std::move(c)), hint);",
                "let out = shorten(Kept { item: c }, &hint);"), "out.item", True),
        alone("read_only_uncalled", "", "", "@", "@", wrong=False),
        alone("mut", "mut ", "mut ", "@", "@"),
        alone("in_ref_cell", "", "", "std::ref_cell<@>", "std::cell::RefCell<@>", "ref_cell"),
        alone("in_mutex", "", "", "std::mutex<@>", "std::sync::Mutex<@>", "mutex"))


CALLABLES = "function_ref", "function", "move_only_function", "transfer_function"


# What owns or refers to a callable in Rust: an object, because its target can be a closure. The
# lifetimes in its signature may not change at all, while those of a function pointer may.
OBJECTS = {"function_ref": "&'c (dyn {} + 'c)", "function": "Box<dyn {}>",
           "move_only_function": "Box<dyn {}>", "transfer_function": "Box<dyn {} + Send>"}


def signature(result, parameter, kind: str = "", rust_object: str = "") -> str:
    """A callable's type. Each part is a lifetime, another signature or None for an `int`."""
    def part(what) -> str:
        if isinstance(what, tuple):
            return signature(*what, kind, rust_object)
        return f"$H({what})" if what else "int" if kind else "i32"
    if not kind:  # unwritten in a signature means bound by it
        result, parameter = ("z" if what == "e" else what for what in (result, parameter))
    bound = "z" in (result, parameter)
    argument = part(parameter) if parameter else ""
    if kind:
        return f"std::{kind}<{'for<lifetime z> ' * bound}{part(result)}({argument})>"
    if rust_object:
        return OBJECTS[rust_object].format("for<'z> " * bound + f"Fn({argument}) -> {part(result)}")
    return "for<'z> " * bound + f"fn({argument}) -> {part(result)}"


# From, to, and the change that is right if this one is wrong. `a` lives longer than `b`, `z`
# is bound by the signature and `e` unwritten.
CHANGES = {
    "parameter_longer": ((None, "b"), (None, "a"), ""),
    "parameter_shorter": ((None, "a"), (None, "b"), "parameter_longer"),
    "result_shorter": (("a", None), ("b", None), ""),
    "result_longer": (("b", None), ("a", None), "result_shorter"),
    "both": (("a", "b"), ("b", "a"), ""),
    "both_longer": (("b", "b"), ("a", "a"), "both"),
    "result_from_static": (("static", None), ("a", None), ""),
    "result_to_static": (("a", None), ("static", None), "result_from_static"),
    "parameter_to_static": ((None, "a"), (None, "static"), ""),
    "parameter_from_static": ((None, "static"), (None, "a"), "parameter_to_static"),
    "bound": (("z", "z"), ("z", "z"), ""),
    "bound_to_written": ((None, "z"), (None, "a"), ""),
    "written_to_bound": ((None, "a"), (None, "z"), "bound_to_written"),
    "unwritten_to_written": ((None, "e"), (None, "a"), ""),
    "written_to_unwritten": ((None, "a"), (None, "e"), "unwritten_to_written"),
    "nested_shorter": ((None, (None, "a")), (None, (None, "b")), ""),
    "nested_longer": ((None, (None, "b")), (None, (None, "a")), "nested_shorter"),
    "same": (("a", "b"), ("a", "b"), "")}
# An object type may give up a lifetime that its signature binds, in Rust as well.
SAME_IN_RUST = "same", "bound", "bound_to_written", "unwritten_to_written"
BASIC = "parameter_longer", "parameter_shorter", "result_shorter", "result_longer"


def right_change(kind: str, change: str) -> str:
    """The change that is right if this one is wrong for this kind of callable."""
    if kind in OBJECTS:
        return "" if change in SAME_IN_RUST else "same"
    return CHANGES[change][2]


# How the callable is handed on: a parameter type and a result type.
CARRIED = {"by_value": ("@", "@"), "read_only": ("@&<c>", "&'c @"), "mut": ("mut @&<c>", "&'c mut @"),
           "in_vector": ("std::vector<@>", "Vec<@>"), "in_generic": ("Wrap<@>", "Wrap<@>")}
WRAP = "struct Wrap<T> {\n  T item;\n  Wrap(T item) : item(std::move(item)) {}\n};\n", "struct Wrap<T> { item: T }\n"


def signatures() -> tuple[Route, ...]:
    routes = []
    for kind in ("function_ptr", *CALLABLES):
        rust_object = kind if kind in OBJECTS else ""
        for way, carried in CARRIED.items():
            for change, (given, wanted, _) in CHANGES.items():
                right = right_change(kind, change)
                if way == "mut" and kind == "function_ref":
                    continue  # what it holds has a slot that cannot be written, so elision ends it
                if way == "mut" and change in BASIC:
                    right = "same"
                elif way != "by_value" and change not in BASIC:
                    if change != "same" or not rust_object and way != "mut":
                        continue
                x, y = (carried[0].replace("@", signature(*s, kind)) for s in (given, wanted))
                value = "x" if "&" in x[-5:] or kind == "function_ref" and way == "by_value" else "std::move(x)"
                u, v = (carried[1].replace("@", signature(*s, rust_object=rust_object)) for s in (given, wanted))
                routes.append(uncalled(f"{kind}_{way}_{change}", T(
                    f"{WRAP[0]}{y} change<lifetime a, lifetime b, lifetime c>({x} x, "
                    f"$H(a)&<b> hint) {{ return {value}; }}",
                    f"{WRAP[1]}fn change<'a, 'b, 'c>(x: {u}, hint: &'b $H(a)) -> {v} {{ x }}"),
                    ("std.functional", "std.utility"),
                    f"callable_variance.{kind}_{way}_{right}" if right else ""))
        # The class's own lifetime, kept in a field and handed on by a method.
        for change in (*BASIC, "same") if rust_object else BASIC:
            given, wanted, _ = CHANGES[change]
            right = right_change(kind, change)
            texts = {"in_field": (
                f"class Keep<lifetime a, lifetime b> {{\n  {signature(*wanted, kind)} item;\n"
                f"public:\n  Keep({signature(*given, kind)} x, $H(a)&<b> hint) : item(std::move(x)) {{}}\n}};",
                "struct Keep<'a, 'b, 'c> { item: @w, rest: [&'c &'b $H(a); 0] }\n"
                "impl<'a, 'b, 'c> Keep<'a, 'b, 'c> { fn new(x: @g, hint: &'b $H(a)) "
                "-> Self { Keep { item: x, rest: [] } } }"),
                "by_method": (
                f"class Keep<lifetime a, lifetime b> {{\n  {signature(*given, kind)} item;\n"
                f"  $H(a)&<b> hint;\npublic:\n  Keep({signature(*given, kind)} x, $H(a)&<b> hint) : "
                f"item(std::move(x)), hint(hint) {{}}\n  {signature(*wanted, kind)}&<this> get() "
                "{ return this.item; }\n};",
                "struct Keep<'a, 'b, 'c> { item: @g, hint: &'b $H(a), rest: [&'c &'b $H(a); 0] }\n"
                "impl<'a, 'b, 'c> Keep<'a, 'b, 'c> { fn get(&self) -> &(@w) { &self.item } }")}
            if rust_object:
                # Through a `mut` reference the caller can store another callable.
                shared, rust = texts["by_method"]
                texts["by_mut_method"] = (
                    shared.replace(f"{{\n  {signature(*given, kind)} item;", f"{{\n  mut {signature(*given, kind)} item;")
                    .replace(f"\n  {signature(*wanted, kind)}&<this> get()", f"\n  mut {signature(*wanted, kind)}&<this> get() mut"),
                    rust.replace("get(&self) -> &(", "get(&mut self) -> &mut (").replace("&self.item", "&mut self.item"))
                if kind == "function_ref":
                    # The lifetime of what it refers to cannot be written, so the result has the
                    # one of `this`. Nobody may hand that on for writing, whatever the signature.
                    shared, rust = texts["by_mut_method"]
                    texts["by_mut_method"] = shared, rust.replace(
                        "fn get(&mut self) -> &mut (@w)", "fn get<'s>(&'s mut self) -> &'s mut (@s)")
            for way, (gti, rust) in texts.items():
                for mark, types in (("@g", given), ("@w", wanted), ("@s", wanted)):
                    written = signature(*types, rust_object=rust_object)
                    rust = rust.replace(mark, written.replace("'c", "'s") if mark == "@s" else written)
                if way == "by_mut_method" and kind == "function_ref":
                    routes.append(uncalled(f"{kind}_{way}_{change}", T(gti, rust), ("std.functional", "std.utility"),
                                           f"callable_variance.{kind}_by_method_same"))
                    continue
                routes.append(uncalled(f"{kind}_{way}_{change}", T(gti, rust), ("std.functional", "std.utility"),
                                       f"callable_variance.{kind}_{way}_{right}" if right else ""))
    return tuple(routes)


# What a target needs, compared with what its callable type promises: how GTI and Rust write each
# pair, with the wrong text of `@` first. Rust's object for an owning callable stands for `BOX`.
OWNING_CALLABLES = {"function": "Box<dyn {}>", "move_only_function": "Box<dyn {}>",
                    "transfer_function": "Box<dyn {} + Send>"}
CONVERTED = {
    "promises_more": (
        "$H(a) same<lifetime a>($H(a) x) { return x; }\nvoid f() { std::KIND<$H(@)($H(_))> call{same}; }",
        "fn same<'a>(x: $H(a)) -> $H(a) { x }\nfn f() { let call: BOX{Fn($H(_)) -> $H(@)} = Box::new(same); }",
        ("static", "_")),
    "static_argument_assigned": (
        "void f(std::KIND<void($H(@1))> x) { std::KIND<void($H(@2))> call = std::move(x); }",
        "fn f(x: BOX{Fn($H(@1))}) { let call: BOX{Fn($H(@2))} = x; }", ("static _", "_ static")),
    "static_argument_in_vector": (
        "void f(mut std::vector<std::KIND<void($H(@2))>>& all, std::KIND<void($H(@1))> x) "
        "{ all.push_back(std::move(x)); }",
        "fn f(all: &mut Vec<BOX{Fn($H(@2))}>, x: BOX{Fn($H(@1))}) { all.push(x); }", ("static _", "_ static")),
    "static_argument_in_field": (
        "class Keep {\n  std::KIND<void($H(@2))> item;\npublic:\n"
        "  Keep(std::KIND<void($H(@1))> x) : item(std::move(x)) {}\n};",
        "struct Keep { item: BOX{Fn($H(@2))} }\n"
        "impl Keep { fn new(x: BOX{Fn($H(@1))}) -> Self { Keep { item: x } } }", ("static _", "_ static")),
    "result_of_capture": (
        'void f() { std::string s{"text"}; std::KIND<std::string_view()> call{'
        "[s = std::move(s)]() -> std::string_view { return @; }}; }",
        'fn f() { let s = String::from("text"); let call: BOX{Fn() -> &\'static str} = '
        "Box::new(move || -> &'static str { let t = s.as_str(); @ }); }", (("s.view()", "t"), ('"text"',) * 2)),
}
# `use` gets a closure that stores its second argument in its first, or only reads it. A closure
# that captures a reference cannot be given to these in GTI today.
STORING = ("void f() { use([](mut $H(_)& out, $H(_) x) -> void { @; }); }",
           "fn f() { hand(|out: &mut $H(_), x: $H(_)| { @; }); }",
           (("out = x", "*out = x"), ("int got = read(x)", "let got = read(&x)")))
HANDED = {
    "override_in_generic_class": (
        "interface Sink { void take(mut $H(_)& out, $H(_) x); };\n"
        "class Model<F> : public Sink {\n  F call;\npublic:\n  Model(F call) : call(std::move(call)) {}\n"
        "  void take(mut $H(_)& out, $H(_) x) override { this.call(out, x); }\n};\n"
        "void use<F>(F call) { Model<F> model{std::move(call)}; }\n",
        "trait Sink { fn take(&self, out: &mut $H(_), x: $H(_)); }\nstruct Model<F> { call: F }\n"
        "impl<F: Fn(&mut $H(_), $H(_))> Sink for Model<F> "
        "{ fn take(&self, out: &mut $H(_), x: $H(_)) { (self.call)(out, x); } }\n"
        "fn hand<F: Fn(&mut $H(_), $H(_))>(call: F) { let model = Model { call }; }\n"),
    "field_in_generic_class": (
        "class Model<F> {\n  F call;\npublic:\n  Model(F call) : call(std::move(call)) {}\n"
        "  void take(mut $H(_)& out, $H(_) x) { this.call(out, x); }\n};\n"
        "void use<F>(F call) {\n  Model<F> model{std::move(call)};\n  int n = 1;\n  mut $H(_) out{n};\n"
        "  { int m = 2; model.take(out, $H(_)(m)); }\n  int seen = read(out);\n}\n",
        "struct Model<F> { call: F }\nimpl<F: Fn(&mut $H(_), $H(_))> Model<F> "
        "{ fn take(&self, out: &mut $H(_), x: $H(_)) { (self.call)(out, x); } }\n"
        "fn hand<F: Fn(&mut $H(_), $H(_))>(call: F) {\n  let model = Model { call };\n  let n = 1;\n"
        "  let mut out = View { value: &n };\n  { let m = 2; model.take(&mut out, View { value: &m }); }\n"
        "  let seen = read(&out);\n}\n"),
    # Stands for a pointer to a generic function, `&apply<F>`, which GTI has no expression for.
    "generic_function_pointer": (
        "void use<F>(F call) {\n  std::function_ptr<void(F&, mut $H(_)&, $H(_))> apply{"
        "[](F& call, mut $H(_)& out, $H(_) x) -> void { call(out, x); }};\n}\n",
        "fn hand<F: Fn(&mut $H(_), $H(_))>(call: F) {\n"
        "  let apply: fn(&F, &mut $H(_), $H(_)) = |call, out, x| call(out, x);\n}\n"),
}
OTHER_CONVERSIONS = {
    "pushes_capture": (
        "void f<lifetime a>($H(a) x) {\n"
        "  auto push = [&x](mut std::vector<$H(_)>& out) -> void { out.push_back(x); };\n"
        "  std::function_ref<void(mut std::vector<$H(@)>&)> call{push};\n}",
        "fn f<'a>(x: $H(a)) {\n  let push = |out: &mut Vec<$H(@)>| out.push(x);\n"
        "  let call: &dyn Fn(&mut Vec<$H(@)>) = &push;\n}", ("_", "a")),
    "pushes_argument": (
        "void push<lifetime a>(mut std::vector<$H(a)>& out, $H(a) x) { out.push_back(x); }\n"
        "void f() { std::function_ptr<@1void(mut std::vector<$H(@2)>&, $H(@2))> call{push}; }",
        "fn push<'a>(out: &mut Vec<$H(a)>, x: $H(a)) { out.push(x); }\n"
        "fn f() { let call: @1fn(&mut Vec<$H(@2)>, $H(@2)) = push; }",
        ((" _", " _"), ("for<lifetime z> |z", "for<'z> |z"))),
    # A closure that keeps its argument needs the longer lifetime that the new type leaves out.
    "keeps_argument_through_function_ref": (
        "void use<lifetime b>(std::function_ref<void($H(b))>& f, $H(b) x) { f(x); }\n"
        "void lend<lifetime a, lifetime b>(std::function_ref<void($H(a))>& f, $H(@) x, $H(a)&<b> hint) { use<@>(f, x); }",
        "fn use_it<'b>(f: &dyn Fn($H(b)), x: $H(b)) { f(x) }\n"
        "fn lend<'a, 'b>(f: &dyn Fn($H(a)), x: $H(@), hint: &'b $H(a)) { use_it(f, x) }", ("b", "a")),
    "keeps_argument_through_move_only_function": (
        "void lend<lifetime a, lifetime b>(std::move_only_function<void($H(a)) mut> f, $H(@) x, $H(a)&<b> hint) {\n"
        "  mut std::move_only_function<void($H(@)) mut> call = std::move(f);\n  call(x);\n}",
        "fn lend<'a, 'b>(f: Box<dyn FnMut($H(a))>, x: $H(@), hint: &'b $H(a)) {\n"
        "  let mut call: Box<dyn FnMut($H(@))> = f;\n  call(x);\n}", ("b", "a")),
    # The same with the closure itself.
    "keeps_argument_in_closure": (
        "void lend<lifetime a, lifetime b>(mut std::function_ref<void($H(a)) mut> f, $H(@1) x, $H(a)&<b> hint) {\n"
        "  mut std::function_ref<void($H(@1)) mut> call = std::move(f);\n  call(x);\n}\n"
        "void f() {\n  int n = 1;\n  mut std::vector<$H(_)> kept{};\n"
        "  mut auto push = [mut &kept]($H(_) x) -> void { kept.push_back(x); };\n"
        "  mut std::function_ref<void($H(_)) mut> erased{push};\n"
        "  { int m = 2; lend(std::move(erased), $H(_)(@2), $H(_)(n)); }\n  int seen = read(kept[0u64]);\n}",
        "fn lend<'a, 'b>(f: &mut dyn FnMut($H(a)), x: $H(@1), hint: &'b $H(a)) {\n"
        "  let call: &mut dyn FnMut($H(@1)) = f;\n  call(x);\n}\n"
        "fn f() {\n  let n = 1;\n  let mut kept: Vec<$H(_)> = Vec::new();\n"
        "  let mut push = |x| kept.push(x);\n"
        "  { let m = 2; lend(&mut push, View { value: &@2 }, &View { value: &n }); }\n  let seen = read(&kept[0]);\n}",
        ("b m", "a n")),
    # An erased callable hides what its target captured. The target passes its argument to a
    # function pointer, which may ask for more than the erased signature says.
    **{f"{kind}_of_captured_pointer": (
        f"int f(std::function_ptr<int($H(@))> g) {{\n"
        f"  mut std::{kind}<int($H(_))> call{{[g]($H(_) x) -> int {{ return g(x); }}}};\n"
        "  int n = 1;\n  return call($H(_)(n));\n}",
        "fn f(g: fn($H(@)) -> i32) -> i32 {\n"
        "  let call: Box<dyn Fn($H(_)) -> i32> = Box::new(move |x: $H(_)| -> i32 { g(x) });\n"
        "  let n = 1;\n  call(View { value: &n })\n}", ("static", "_"))
       for kind in ("function", "move_only_function")},
    "function_of_captured_closure": (
        "int f(std::function_ptr<int($H(@))> g) {\n"
        "  auto inner = [g]($H(@) x) -> int { return g(x); };\n"
        "  std::function<int($H(_))> call{[inner]($H(_) x) -> int { return inner(x); }};\n"
        "  int n = 1;\n  return call($H(_)(n));\n}",
        "fn f(g: fn($H(@)) -> i32) -> i32 {\n  let inner = move |x: $H(@)| -> i32 { g(x) };\n"
        "  let call: Box<dyn Fn($H(_)) -> i32> = Box::new(move |x: $H(_)| -> i32 { inner(x) });\n"
        "  let n = 1;\n  call(View { value: &n })\n}", ("static", "_")),
    "override_of_generic_field": (
        "interface Ask { int ask($H(_) x); };\n"
        "class Model<std::copy_constructible F> : public Ask {\n  F call;\npublic:\n"
        "  Model(F call) : call(call) {}\n"
        "  int ask($H(_) x) override { return this.call(x); }\n};\n"
        "int through(Ask& to) { int n = 1; return to.ask($H(_)(n)); }\n"
        "int f(std::function_ptr<int($H(@))> g) {\n"
        "  Model<std::function_ptr<int($H(@))>> model{g};\n  return through(model);\n}",
        "trait Ask { fn ask(&self, x: $H(_)) -> i32; }\nstruct Model<F> { call: F }\n"
        "impl<F: Fn($H(_)) -> i32> Ask for Model<F> "
        "{ fn ask(&self, x: $H(_)) -> i32 { (self.call)(x) } }\n"
        "fn through(to: &dyn Ask) -> i32 { let n = 1; to.ask(View { value: &n }) }\n"
        "fn f(g: fn($H(@)) -> i32) -> i32 { let model = Model { call: g }; through(&model) }",
        ("static", "_")),
}
PROMISED_TASK = (
    "async int read_later(int& n) { await std::async::yield_now(); return n; }\n"
    "interface Maker { std::task<int> make(); };\nclass Own : public Maker {\n  int n = 1;\npublic:\n"
    "  Own() = default;\n  std::task<int@> make() override { return read_later(this.n); }\n};",
    "use std::{future::Future, pin::Pin};\nasync fn read_later(n: &i32) -> i32 { *n }\n"
    "trait Maker { fn make(&self) -> Pin<Box<dyn Future<Output = i32> + '_>>; }\nstruct Own { n: i32 }\n"
    "impl Maker for Own { fn make(&self) -> Pin<Box<dyn Future<Output = i32> + @>> "
    "{ Box::pin(read_later(&self.n)) } }", ((", static", "'static"), ("", "'_")))


def conversions() -> tuple[Route, ...]:
    routes = []

    def add(name: str, gti: str, rust: str, choices, modules=()) -> None:
        for end, choice in zip(("wrong", "right"), choices):
            texts = []
            for text, value in zip((gti, rust), (choice, choice) if isinstance(choice, str) else choice):
                parts = value.split("|" if "|" in value else " ")
                if "@1" in text:
                    text = text.replace("@1", parts[0]).replace("@2", parts[1])
                texts.append(text.replace("@", value))
            routes.append(uncalled(
                f"{name}_{end}", T(*texts), ("std.functional", "std.utility", *modules),
                f"callable_conversion.{name}_right" if end == "wrong" else "", owners=("int",)))

    for name, (gti, rust, choices) in CONVERTED.items():
        for kind, box in OWNING_CALLABLES.items():
            if (kind, name) == ("function", "result_of_capture"):
                continue  # it copies its target, and a closure that owns a string has no copy
            add(f"{kind}_{name}", gti.replace("KIND", kind),
                re.sub(r"BOX\{(.*?)\}", lambda m: box.replace("{}", m[1]), rust), choices)
    for name, (gti, rust) in HANDED.items():
        add(name, gti + STORING[0], rust + STORING[1], STORING[2])
    for name, (gti, rust, choices) in OTHER_CONVERSIONS.items():
        add(name, gti, rust, choices)
    add("method_promises_static_task", *PROMISED_TASK, modules=("std.async",))
    return tuple(routes)


CONTAINERS = {**{name: "$H(@)" for name in ("vector", "deque", "list", "forward_list")},
              "array": "$H(@), 2", "map": "int, $H(@)"}
# One row for each kind of type that has a lifetime `@`: in GTI, in Rust, how it may change
# (`+` shorter, `-` longer, `=` not at all) and the modules it needs.
KIND_ROWS = {
    "class": ("$H(@)", "$H(@)", "+", ""),
    "reference": ("int&<@>", "&'@ i32", "+", ""),
    "mut_reference": ("mut int&<@>", "&'@ mut i32", "+", ""),
    "string_view": ("std::string_view<@>", "&'@ str", "+", "string_view"),
    "c_string": ("c_string<@>", "&'@ std::ffi::CStr", "+", ""),
    "enum": ("Slot<@>", "Slot<'@>", "+", ""),
    "enum_argument": ("Choice<$H(@)>", "Choice<$H(@)>", "+", ""),
    "derived": ("Derived<@>", "Derived<'@>", "+", ""),
    "unused_argument": ("Unused<$H(@)>", "Unused<$H(@)>", "=", ""),
    "second_argument": ("Two<int, $H(@)>", "Two<i32, $H(@)>", "+", ""),
    "raw_pointer": ("$H(@)*", "*mut $H(@)", "=", ""),
    "const_raw_pointer": ("const $H(@)*", "*const $H(@)", "+", ""),
    "array": ("$H(@)[2]", "[$H(@); 2]", "+", ""),
    "interface": ("Look<@>&<c>", "&'c (dyn Look<'@> + 'c)", "=", ""),
    "unique_interface": ("std::unique_ptr<Look<@>>", "Box<dyn Look<'@>>", "=", "memory"),
    "task": ("std::task<$H(@)>", "std::future::Ready<$H(@)>", "+", "async"),
    "std_array": ("std::array<$H(@), 2>", "[$H(@); 2]", "+", "array"),
    "weak_ptr": ("std::weak_ptr<$H(@)>", "std::rc::Weak<$H(@)>", "+", "memory"),
    "expected_error": ("expected<int, $H(@)>", "Result<i32, $H(@)>", "+", ""),
    "ref_cell": ("std::ref_cell<$H(@)>", "std::cell::RefCell<$H(@)>", "=", "ref_cell"),
    "mutex": ("std::mutex<$H(@)>", "std::sync::Mutex<$H(@)>", "=", "mutex"),
    "span": ("std::span<$H(@), c>", "&'c [$H(@)]", "+", "span"),
    "span_lifetime": ("std::span<int, @>", "&'@ [i32]", "+", "span"),
    "mutable_span": ("std::mutable_span<$H(@)>&<c>", "&'c mut [$H(@)]", "=", "span"),
    "paired_span": ("std::paired_span<$H(@), int>&<c>", "&'c (*mut $H(@), *mut i32)", "=", "paired_span"),
    **{f"{name}_iterator": (f"std::{name}<{item}>::const_iterator", "std::slice::Iter<'c, $H(@)>", "+", name)
       for name, item in CONTAINERS.items()},
    **{f"{name}_mut_iterator": (f"std::{name}<{item}>::iterator", "std::slice::IterMut<'c, $H(@)>", "=", name)
       for name, item in CONTAINERS.items()},
    "span_iterator": ("std::span<$H(@), c>::const_iterator", "std::slice::Iter<'c, $H(@)>", "+", "span"),
    "mutable_span_iterator": ("std::mutable_span<$H(@)>::iterator", "std::slice::IterMut<'c, $H(@)>", "=", "span"),
    "map_key": ("std::map<Key<@>, int>", "std::collections::BTreeMap<Key<'@>, i32>", "+", "map"),
    "set": ("std::set<Key<@>>", "std::collections::BTreeSet<Key<'@>>", "+", "set"),
    "set_key_iterator": ("std::set<Key<@>>::const_iterator", "std::slice::Iter<'c, Key<'@>>", "+", "set"),
    "set_insert_iterator": ("std::set<Key<@>>::iterator", "std::slice::IterMut<'c, Key<'@>>", "=", "set"),
    "unordered_map_iterator": ("std::unordered_map<std::string_view<@>, int>::const_iterator",
                               "std::slice::Iter<'c, &'@ str>", "+", "unordered_map string_view"),
    "unordered_map_mut_iterator": ("std::unordered_map<std::string_view<@>, int>::iterator",
                                   "std::slice::IterMut<'c, &'@ str>", "=", "unordered_map string_view"),
    "unordered_set_key_iterator": ("std::unordered_set<std::string_view<@>>::const_iterator",
                                   "std::slice::Iter<'c, &'@ str>", "+", "unordered_set string_view"),
    "unordered_set_insert_iterator": ("std::unordered_set<std::string_view<@>>::iterator",
                                      "std::slice::IterMut<'c, &'@ str>", "=", "unordered_set string_view"),
    # A guard holds the cell itself, so the cell's own rule counts.
    "ref_cell_guard": ("std::ref_cell_guard<$H(@)>", "&'c std::cell::RefCell<$H(@)>", "=", "ref_cell"),
    "ref_cell_mut_guard": ("std::ref_cell_mut_guard<$H(@)>", "std::cell::RefMut<'c, $H(@)>", "=", "ref_cell"),
    "mutex_guard": ("std::mutex_guard<$H(@)>", "std::sync::MutexGuard<'c, $H(@)>", "=", "mutex"),
    "inline_polymorphic": ("std::inline_polymorphic<Look<@>, 64, 8>", "Box<dyn Look<'@>>", "=", "polymorphic"),
    "buffered_reader": ("std::io::buffered_reader<Feed<@>>", "&'c mut Feed<'@>", "=", "io span cstdio"),
    "buffered_writer": ("std::io::buffered_writer<Feed<@>>", "&'c mut Feed<'@>", "=", "io span cstdio"),
    "server_connection": ("std::http::server_connection<Feed<@>>", "Feed<'@>", "+", "http io span cstdio"),
    "output_step": ("std::http::output_step<@>", "Slot<'@>", "+", "http"),
    "either": ("std::async::either<$H(@), int>", "Result<$H(@), i32>", "+", "async"),
    "timed": ("std::async::timed<$H(@)>", "Result<$H(@), $H(@)>", "+", "async"),
    # A channel keeps its values behind a mutex. An object with a reference is not relocatable.
    **{name: (f"std::async::{name}<std::string_view<@>>", "std::sync::Arc<std::sync::Mutex<&'@ str>>", "=",
              "async.channel string_view") for name in ("channel", "sender", "receiver")},
    "next_awaitable": ("std::async::next_awaitable<$H(@)>", "&'c mut Unused<$H(@)>", "=", "async"),
    # Untyped storage that declares nothing.
    "uninitialized": ("std::uninitialized<$H(@)>&<c>", "&'c std::cell::UnsafeCell<$H(@)>", "=", "memory"),
    # The elements may hold no borrow, but the resource may.
    "resource_ref": ("std::resource_ref<Source<@>>", "&'c Source<'@>", "+", "resource memory"),
    "resource_vector": ("std::resource_vector<int, Source<@>>", "&'c Source<'@>", "+",
                        "resource memory resource_vector"),
    "resource_storage": ("std::resource_storage<int, Source<@>>", "&'c Source<'@>", "+", "resource memory"),
    "resource_vector_iterator": ("std::resource_vector<int, Source<@>>::const_iterator", "&'c Source<'@>", "+",
                                 "resource memory resource_vector"),
    "resource_vector_mut_iterator": ("std::resource_vector<int, Source<@>>::iterator", "TwoMut<'c, 'c, Source<'@>>",
                                     "=", "resource memory resource_vector"),
    "unexpected_value": ("std::unexpected_value<$H(@)>", "Choice<$H(@)>", "+", ""),
    # A class that stores nothing puts no limit on its argument (LC-4). Rust has no word for
    # that; a marker that may shrink is the closest.
    "empty_class": ("Empty<$H(@)>", "Nothing<$H(@)>", "+", ""),
    "mut_empty_class": ("mut Empty<$H(@)>&<c>", "&'c mut Nothing<$H(@)>", "=", ""),
    # No field has the argument, so nothing says how it may change.
    "pack": ("Pack<$H(@), int>", "Unused<$H(@)>", "=", ""),
    "codec": ("std::json::codec<$H(@)>", "Nothing<$H(@)>", "+", "json"),
    "formatter": ("std::formatter<$H(@)>", "Unused<$H(@)>", "=", "format"),
    "task_group": ("std::async::task_group<$H(@)>", "Unused<$H(@)>", "=", "async"),
    "forward_list_sentinel": ("std::forward_list<$H(@)>::sentinel", "Nothing<$H(@)>", "+", "forward_list"),
    "hash": ("std::hash<$H(@)>", "Unused<$H(@)>", "=", "functional"),
    "default_hash": ("std::default_hash<$H(@)>", "Nothing<$H(@)>", "+", "functional"),
    "less": ("std::less<Key<@>>", "Nothing<Key<'@>>", "+", "functional"),
    "greater": ("std::greater<Key<@>>", "Nothing<Key<'@>>", "+", "functional"),
    "equal_to": ("std::equal_to<Key<@>>", "Nothing<Key<'@>>", "+", "functional"),
    "not_equal_to": ("std::not_equal_to<Key<@>>", "Nothing<Key<'@>>", "+", "functional"),
    "unordered_map_key": ("std::unordered_map<std::string_view<@>, int>",
                          "std::collections::HashMap<&'@ str, i32>", "+", "unordered_map string_view"),
    "unordered_set": ("std::unordered_set<std::string_view<@>>", "std::collections::HashSet<&'@ str>",
                      "+", "unordered_set string_view"),
    "experimental_optional": ("std::experimental::optional<$H(@)>", "Option<$H(@)>", "+",
                              "experimental.optional"),
    "arena": ("std::arena<$H(@)>", "Vec<$H(@)>", "+", "memory"),
    "pool": ("std::pool<$H(@)>", "Vec<$H(@)>", "+", "memory"),
    "format_pattern": ("std::format_pattern<$H(@)>", "Unused<$H(@)>", "=", "format"),
    **{name: (gti.replace("@", "$H(@)"), rust.replace("@", "$H(@)"), "+", MODULES.get(name, name))
       for name, (gti, rust, *_) in OWNING.items()},
    **{f"{kind}_{part}": (signature(*form, kind).replace("(a)", "(@)"),
                          f"({signature(*form, rust_object=kind if kind in OBJECTS else '')})".replace("(a)", "(@)"),
                          "=" if kind in OBJECTS else way, "functional")
       for kind in ("function_ptr", *CALLABLES)
       for part, form, way in (("result", ("a", None), "+"), ("parameter", (None, "a"), "-"))}}
# The kinds of `SemanticType` and the rows that have them. A kind without slots says why.
TYPE_KINDS = {
    "StringView": ("string_view",), "CString": ("c_string",),
    "RawPointer": ("raw_pointer", "const_raw_pointer"), "Array": ("array",), "Class": ("class", "derived"),
    "Enum": ("enum", "enum_argument"), "Reference": ("reference", "mut_reference"),
    "UniqueOwner": ("unique_ptr", "unique_interface"), "SharedPointer": ("shared_ptr",),
    "FunctionSignature": ("function_result", "function_parameter"),
    **{kind: "a scalar has no lifetime" for kind in (
        "Void", "Int8", "Int16", "Int32", "Int64", "UInt8", "UInt16", "UInt32", "UInt64", "Float",
        "Double", "Bool", "Char", "NullPtr")},
    **{kind: "a function item has no slot (LC-1)" for kind in ("Function", "FunctionItem", "NativeFunction")},
    "Unknown": "stands for an error", "TypeName": "names a type and is no value",
    "TypeParameter": "every row is also an argument of `Wrap` and of `std::vector`",
    "TypePack": ("pack",), "Lambda": "cannot be named in a signature; see the closure shapes"}
# The library's generic types without a row of their own name.
LIBRARY_ROWS = {
    **{name: f"its argument may hold no borrow (std::storage_element); its own slot: library_view.{view}"
       for name, view in {
           "arena_iterator": "arena_iterator", "arena_mut_iterator": "arena_mut_iterator",
           "sparse_iterator": "pool_iterator", "sparse_mut_iterator": "pool_mut_iterator",
           "storage_iterator": "string_iterator", "string_mut_iterator": "string_mut_iterator",
           "paired_span_element": "paired_span_element", "paired_span_iterator": "paired_span_iterator"}.items()},
    **{name: "no program can name it" for name in (
        "vector_consuming_range", "polymorphic_storage", "blocking_job", "async_pool_result", "async_pool_run",
        "async_pool_run_with", "async_pool_spawn", "async_pool_spawn_with", "map_entry", "map_entry_projection",
        "map_node", "unordered_map_node", "unordered_map_nodes", "unordered_map_entry_projection",
        "function_pointer", "key_removal_predicate", "shared_owner", "unique_owner", "uninitialized_storage",
        "prefix_owner", "prefix_slots", "prefix_drain", "prefix_suffix_drain", "raw_buffer", "sparse_slots",
        "sparse_drain", "bulk_relocation_probe", "resource_lease", "forward_list_node", "mutex_lock_token",
        "thread_result_handle", "check_operand", "scalar_check_operand", "async_channel_source",
        "async_channel_state", "temporal_formatter")},
    **{name: "its argument is a unit or a time, which holds nothing" for name in (
        "duration", "unit", "time_pattern", "prepared_time_pattern")},
    **{name: "computes the type of `expected`, which has a row" for name in (
        "expected_error_identity", "expected_mapping", "expected_state", "expected_void_state")},
    **{name: "its argument is a scalar or a value" for name in (
        "atomic", "atomic_compare_exchange_result", "simd", "simd_iterator", "simd_mut_iterator", "simd_mask",
        "simd_mask_iterator", "simd_mask_mut_iterator", "sort_less", "text_view_iterator")},
    **{name: "its argument is a stream buffer" for name in (
        "basic_ios", "basic_istream", "basic_ostream", "basic_iostream")},
    **{name: "a part of a type that has a row" for name in (
        "ref_cell_node", "span_owner", "atomic_storage", "object_producer", "payload_producer", "list_node",
        "list_slot", "list_sentinel", "deque_node", "deque_slot", "optional_state", "mutex_storage",
        "thread_result", "resource_prefix_owner", "inline_payload_probe", "storage", "shared_payload_guard",
        "implicit_weak_guard", "signature_lane")},
    **{prefix + suffix: "a part of the callables" for prefix in (
        "", "move_", "once_", "once_move_", "mut_", "mut_move_")
       for suffix in ("function_target", "function_model")},
    **{f"{prefix}transfer_function_{part}": "a part of the callables" for prefix in ("", "mut_", "once_")
       for part in ("model", "target")},
    **{f"{first}move_{second}reference_{part}": "a part of the callables" for first in ("", "mut_")
       for second in ("", "mut_") for part in ("target", "model")}}
SLOT_TYPES = (
    WRAP[0] + "enum Slot<lifetime a> { none, some(int&<a> n) };\n"
    "enum Choice<T> { none, some(T item) };\n"
    "class Base<lifetime a> {\npublic:\n  int&<a> n;\n  Base(int&<a> n) : n(n) {}\n};\n"
    "class Derived<lifetime a> : public Base<a> {\npublic:\n  Derived(int&<a> n) : Base<a>(n) {}\n};\n"
    "struct Unused<T> {\n  int n = 0;\n  Unused() {}\n};\nstruct Empty<T> {\n  Empty() {}\n};\n"
    "struct Two<A, B> {\n  A first;\n  B second;\n"
    "  Two(A first, B second) : first(std::move(first)), second(std::move(second)) {}\n};\n"
    "interface Look<lifetime a> { int look(int&<a> at); };\n"
    "struct Pack<Ts...> {\n  int n = 0;\n  Pack() {}\n};\n"
    "class Key<lifetime a> {\npublic:\n  int&<a> n;\n  Key(int&<a> n) : n(n) {}\n"
    + "".join(f"  bool operator{sign}(Key& o) {{ return this.n {sign} o.n; }}\n"
              for sign in ("<", "<=", ">", ">=", "==", "!=")) + "};\n",
    WRAP[1] + "enum Slot<'a> { None, Some(&'a i32) }\nenum Choice<T> { None, Some(T) }\n"
    "struct Base<'a> { n: &'a i32 }\nstruct Derived<'a> { base: Base<'a> }\n"
    "struct Unused<T> { rest: std::marker::PhantomData<std::cell::Cell<T>> }\n"
    "struct TwoMut<'l, 'o, T> { from: &'o mut &'l mut T }\n"
    "struct Nothing<T> { rest: std::marker::PhantomData<fn() -> T> }\n"
    "struct Two<A, B> { first: A, second: B }\nstruct Key<'a> { n: &'a i32 }\ntrait Look<'a> { fn look(&self, at: &'a i32) -> i32; }\n")


# With a second parameter that borrows, the unwritten slot of these results has two lifetimes to
# choose from, which is an error of its own. What relates the lifetimes comes in the same object.
ALONE = re.compile(r".*_(iterator|guard)|resource_.*|next_awaitable|buffered_.*|server_connection|output_step|either|timed"
                   r"|unexpected_value|inline_polymorphic")
WITH = ("struct With<T, lifetime a, lifetime b> {\n  mut T item;\n  $H(b)&<a> hint;\n"
        "  With(T item, $H(b)&<a> hint) : item(std::move(item)), hint(hint) {}\n};\n",
        "struct With<'a, 'b, T> { item: T, hint: &'a $H(b) }\n")
# A stream that borrows, for the types that read from one. It needs `std.cstdio` and `std.span`.
FEED = ("class Feed<lifetime a> {\n  mut int&<a> n;\npublic:\n  Feed(mut int&<a> n) : n(n) {}\n"
        "  expected<std::size_t, std::io_errc> read_some(mut std::mutable_span<uint8_t>& output) mut "
        "{ return std::size_t(0); }\n"
        "  expected<std::size_t, std::io_errc> write_some(std::span<uint8_t>& input) mut "
        "{ return std::size_t(0); }\n"
        "  expected<void, std::io_errc> flush() mut { return; }\n};\n",
        "struct Feed<'a> { n: &'a i32 }\n")
SOURCE = ("class Source<lifetime a> {\n  std::process_resource process{};\n  int&<a> n;\npublic:\n"
          "  Source(int&<a> n) : n(n) {}\n"
          "  unsafe expected<std::raw_allocation, std::alloc_errc> allocate(std::layout request) "
          "{ unsafe { return this.process.allocate(request); } }\n"
          "  unsafe void release(std::raw_allocation allocation) "
          "{ unsafe { this.process.release(allocation); } }\n};\n",
          "struct Source<'a> { n: &'a i32 }\n")


# Its second lifetime can't be written through `::iterator`. With the first one it stands behind a
# `mut` reference, so a result that leaves both out is ambiguous, in Rust as well (E0106).
TWO_UNWRITTEN = "resource_vector_mut_iterator"
# What no `std::vector` holds, whatever its lifetimes are.
NO_ELEMENT = "reference", "mut_reference", "array", "mutex", "task"


def slots() -> tuple[Route, ...]:
    """Each kind of type is returned with a lifetime that nothing relates to its own."""
    routes = []
    for name, (gti, rust, way, modules) in KIND_ROWS.items():
        for nested, outer, rust_outer in (("", "@", "@"), ("_in_generic", "Wrap<@>", "Wrap<@>"),
                                          ("_in_vector", "std::vector<@>", "Vec<@>")):
            if nested and gti.endswith("&<c>") or nested == "_in_vector" and name in NO_ELEMENT:
                continue
            def written(region: str) -> tuple[str, str]:
                return (outer.replace("@", gti.replace("@", region)),
                        rust_outer.replace("@", rust.replace("@", region)))
            value = "x" if not nested and re.search(r"&<.>$|\*$|^std::string_view|^c_string", gti) else "std::move(x)"
            right = {"+": ("b", "$H(b)&<a>", "&'a $H(b)"), "-": ("b", "$H(a)&<b>", "&'b $H(a)"),
                     "=": ("a", "int&<a>", "&'a i32")}[way]
            unclear = name == TWO_UNWRITTEN
            twin = "type_slot.two_mut_written" if unclear else f"type_slot.{name}{nested}"
            forms = [("_unrelated", ("b", "int&<a>", "&'a i32"), twin), ("", right, twin if unclear else "")]
            if ALONE.fullmatch(name):  # today's rule for a lifetime without a supplier hides the body
                forms.append(("_unrelated_supplied", ("b", "int&<a>", "&'a i32"), twin))
            if way == "=":  # neither direction, even with the relation that a change needs
                forms += [("_shorter", ("b", "$H(b)&<a>", "&'a $H(b)"), twin),
                          ("_longer", ("b", "$H(a)&<b>", "&'b $H(a)"), twin)]
            for suffix, (source, hint, rust_hint), wrong in forms:
                x, u = written(source)
                extra, rust_extra, result = f", {hint} hint", f", hint: {rust_hint}", value
                classes, rust_classes = FEED if "Feed" in gti else SOURCE if "Source" in gti else ("", "")
                if ALONE.fullmatch(name):
                    extra, rust_extra = (", int&<a> other", ", other: &'a i32") if "supplied" in suffix else ("", "")
                    if "$H" in hint:  # the change needs a relation
                        classes, rust_classes = classes + WITH[0], rust_classes + WITH[1]
                        order = "a, b" if "$H(b)" in hint else "b, a"
                        x, u = f"mut With<{x}, {order}>", f"With<'{order.replace(', ', ', ' + chr(39))}, {u}>"
                        result = "std::move(x.item)"
                returned = written("a")[1].replace("'c", "'_") if unclear else written("a")[1]
                if unclear:
                    u = u.replace("'c", "'_")
                routes.append(uncalled(f"{name}{nested}{suffix}", T(
                    SLOT_TYPES[0] + classes + f"{written('a')[0]} pass<lifetime a, lifetime b, "
                    f"lifetime c>({x} x{extra}) {{ return {result}; }}",
                    SLOT_TYPES[1] + rust_classes + f"fn pass<'a, 'b, 'c>(x: {u}{rust_extra}) "
                    f"-> {returned} {{ {'x.item' if '.item' in result else 'x'} }}"),
                    ("std.utility", "std.vector", *(f"std.{module}" for module in modules.split())),
                    wrong, owners=("int",)))
    # The same without the library, and with both lifetimes written.
    for suffix, gti, rust in (("elided", ("Step", "", "Step"), ("Step", "", "Step")),
                              ("written", ("Step<a, b>", "<lifetime a, lifetime b>", "Step<a, b>"), ("Step<'a, 'b>", "<'a, 'b>", "Step<'a, 'b>"))):
        routes.append(uncalled(f"two_mut_{suffix}", T(
            "class Ref<lifetime a> {\npublic:\n  int&<a> n;\n  Ref(int&<a> n) : n(n) {}\n};\n"
            "[[unsafe_disjoint]] class Step<lifetime lease, lifetime owner> {\n  mut Ref<lease>&<owner> from;\npublic:\n"
            "  Step(mut Ref<lease>&<owner> from) : from(from) {}\n};\n"
            f"{gti[0]} pass{gti[1]}({gti[2]} x) {{ return std::move(x); }}",
            "struct Ref<'a> { n: &'a i32 }\nstruct Step<'l, 'o> { from: &'o mut Ref<'l> }\n"
            f"fn pass{rust[1]}(x: {rust[2]}) -> {rust[0]} {{ x }}"), ("std.utility",),
            "type_slot.two_mut_written" if suffix == "elided" else "", owners=("int",)))
    return tuple(routes)


def results_only() -> tuple[Route, ...]:
    """The lifetime occurs only in the result. Such a function returns nothing that it borrowed."""
    look = ("class Look<lifetime a> {\npublic:\n  int&<a> n;\n  Look(int&<a> n) : n(n) {}\n};\n",
            "#[derive(Clone, Copy)]\nstruct Look<'a> { n: &'a i32 }\n")
    routes = []
    for name, (gti, rust), (empty, rust_empty), (filled, rust_filled) in (
            ("list", ("std::vector<Look<a>>", "Vec<Look<'a>>"),
             ("mut std::vector<Look<a>> out{}; return out;", "vec![]"),
             ("mut std::vector<Look<a>> out{}; out.push_back(Look<_>(x)); return out;", "vec![Look { n: x }]")),
            ("text", ("std::string_view<a>", "&'a str"), ('return "text";', '"text"'), ("return x.view();", "x")),
            ("texts", ("std::vector<std::string_view<a>>", "Vec<&'a str>"),
             ('mut std::vector<std::string_view<a>> out{}; out.push_back("text"); return out;', 'vec!["text"]'),
             ("mut std::vector<std::string_view<a>> out{}; out.push_back(x.view()); return out;", "vec![x]")),
            ("constant", ("Look<a>", "Look<'a>"), ("return Look<_>(one);", "Look { n: &ONE }"),
             ("return Look<_>(x);", "Look { n: x }")),
            ("enum", ("Maybe<a>", "Maybe<'a>"), ("return Maybe<_>::none;", "Maybe::None"),
             ("return Maybe<_>::some(x);", "Maybe::Some(x)"))):
        text = name.startswith("text")
        given, rust_given = ("std::string&<b> x", "x: &'b str") if text else ("int&<b> x", "x: &'b i32")
        before = look[0] + {"constant": "constexpr int one = 1;\n",
                            "enum": "enum class Maybe<lifetime a> { none, some(int&<a> n) };\n"}.get(name, "")
        rust_before = look[1] + {"constant": "static ONE: i32 = 1;\n",
                                 "enum": "enum Maybe<'a> { None, Some(&'a i32) }\n"}.get(name, "")
        for suffix, body, rust_body, parameters, rust_parameters, regions, rust_regions, wrong in (
                ("", empty, rust_empty, "", "", "lifetime a", "'a", False),
                ("_filled", filled, rust_filled, given, rust_given, "lifetime a, lifetime b", "'a, 'b", True)):
            routes.append(uncalled(name + suffix, T(
                f"{before}{gti} make<{regions}>({parameters}) {{ {body} }}",
                f"{rust_before}fn make<{rust_regions}>({rust_parameters}) -> {rust} {{ {rust_body} }}"),
                ("std.vector", "std.string", "std.string_view"), f"results_only.{name}" if wrong else "", owners=("int",)))
        routes.append(uncalled(name + "_relayed", T(
            f"{before}{gti} make<lifetime a>() {{ {empty} }}\n{gti} again<lifetime a>() {{ return make(); }}",
            f"{rust_before}fn make<'a>() -> {rust} {{ {rust_empty} }}\nfn again<'a>() -> {rust} {{ make() }}"),
            ("std.vector", "std.string", "std.string_view"), owners=("int",)))
    return tuple(routes)


# A view of the library: a local `c` it looks at, its type, how it is made, a change of `c`
# that ends it, a use, and the modules. No lifetime of these types can be written, so only a
# caller shows whether the checker has a slot for the owner.
VECTOR = "mut std::vector<int> c{}; c.push_back(1);"
PAIRED = "std::paired_span<int, int>"
BOTH = VECTOR + " mut std::vector<int> d{}; d.push_back(1);"
OVER_BOTH = f"{BOTH} {PAIRED} s{{c.as_span(), d.as_span()}};"
TABLE = ("mut auto made = std::try_make_{}<int>(4u64); mut std::{}<int> c = std::move(made).value(); "
         "[[discard]] c.try_insert(1);")
VIEWS = {
    "mutable_span": (VECTOR, "std::mutable_span<int>", "c.as_mutable_span()", "c.clear();", "kept[0u64]", "span vector"),
    "span": (VECTOR, "std::span<int>", "c.as_span()", "c.clear();", "kept[0u64]", "span vector"),
    "span_iterator": (VECTOR + " std::span<int> s = c.as_span();", "std::span<int>::const_iterator", "s.begin()",
                      "c.clear();", "*kept", "span vector"),
    "mutable_span_iterator": (VECTOR + " mut std::mutable_span<int> s = c.as_mutable_span();",
                              "std::mutable_span<int>::iterator", "s.begin_mut()", "c.clear();", "*kept", "span vector"),
    "paired_span": (BOTH, PAIRED, f"{PAIRED}(c.as_span(), d.as_span())", "c.clear();", "int(kept.size())",
                    "paired_span span vector"),
    "paired_span_second": (BOTH, PAIRED, f"{PAIRED}(c.as_span(), d.as_span())", "d.clear();", "int(kept.size())",
                           "paired_span span vector"),
    "paired_span_iterator": (OVER_BOTH, f"{PAIRED}::const_iterator", "s.begin()", "c.clear();", "(*kept).first()",
                             "paired_span span vector"),
    "paired_span_element": (OVER_BOTH, f"{PAIRED}::value_type", "*s.begin()", "c.clear();", "kept.first()",
                            "paired_span span vector"),
    "resource_ref": ("mut std::process_resource c{};", "std::resource_ref<std::process_resource>", "bound(c)",
                     "renew(c);", "used(kept)", "resource")}
for _name, _made, _end in (
        *((name, f"mut std::{name}<int> c{{}}; c.{add}(1);", "c.clear();") for name, add in (
            ("vector", "push_back"), ("deque", "push_back"), ("list", "push_back"), ("forward_list", "push_front"),
            ("set", "insert"), ("unordered_set", "insert"))),
        ("array", "mut std::array<int, 2> c = std::array<int, 2>({1, 2});", "c[0u64] = 2;"),
        ("map", "mut std::map<int, int> c{}; c.insert(1, 1);", "c.clear();"),
        ("unordered_map", "mut std::unordered_map<int, int> c{}; c.insert_or_assign(1, 1);", "c.clear();"),
        ("string", 'mut std::string c{"text"};', "c.clear();"),
        ("arena", TABLE.format("arena", "arena"), "c.reset();"), ("pool", TABLE.format("pool", "pool"), "c.clear();")):
    _type = "std::string" if _name == "string" else "std::" + _name + {
        "array": "<int, 2>", "map": "<int, int>", "unordered_map": "<int, int>"}.get(_name, "<int>")
    _use = "(*kept == 't' ? 1 : 2)" if _name == "string" else "kept.key()" if _name.endswith("map") else "*kept"
    _module = "memory" if _name in ("arena", "pool") else _name
    VIEWS[f"{_name}_iterator"] = (_made, f"{_type}::const_iterator", "c.cbegin()", _end,
                                  "kept->first" if _name.endswith("map") else _use, _module)
    VIEWS[f"{_name}_mut_iterator"] = (
        _made + (" mut auto put = c.insert(2);" if _name.endswith("set") else ""), f"{_type}::iterator",
        "std::move(put.first)" if _name.endswith("set") else "c.begin_mut()", _end, _use, _module)
RESOURCE = ("std::resource_ref<std::process_resource> bound(std::process_resource& c) "
            "{ unsafe { return std::bind_resource(c); } }\n"
            "void renew(mut std::process_resource& c) { c = std::process_resource(); }\n"
            "int used(std::resource_ref<std::process_resource>& kept) { return 1; }\n")


def library_view(name: str, wrong: bool) -> Route:
    """A function hands the view on. What it looks at changes after its last use, or before it."""
    made, kind, view, change, use, modules = VIEWS[name]
    mutable, second = "mut" in name, name.endswith("_second")
    steps = [f"int n = {use};", change]
    rust = ["let n = kept.at.len() as i32;", "d.clear();" if second else "c.clear();"]
    if wrong:
        steps.reverse()
        rust.reverse()
    borrow = "&'v mut" if mutable else "&'v"
    return variant(name + ("_changed" if wrong else ""), T(
        (RESOURCE if name == "resource_ref" else "") + f"{kind} same_view({kind} x) {{ return std::move(x); }}",
        f"struct Look<'v> {{ at: {borrow} Vec<i32>, other: &'v Vec<i32> }}\n"
        "fn same_view<'v>(x: Look<'v>) -> Look<'v> { x }"), NONE, T(
        f"{made}\n  mut {kind} kept = same_view({view});\n  " + "\n  ".join(steps),
        "let mut c = vec![1];\n  let mut d = vec![1];\n"
        f"  let kept = same_view(Look {{ at: {borrow.replace(chr(39) + 'v', '').strip()} c, other: &d }});\n  "
        + "\n  ".join(rust)), Pair("n", "n"), None, repeatable=False, inner=True, never=wrong,
        owners=("int",), holders=ONE, imports=tuple(f"std.{m}" for m in modules.split() if m != "string"),
        twin=f"library_view.{name}" if wrong else "")


WRITTEN = ("class Look<lifetime a> {\npublic:\n  int&<a> n;\n  Look(int&<a> n) : n(n) {}\n};\n"
           "T same<T>(T x) { return std::move(x); }\n",
           "#[derive(Clone, Copy)]\nstruct Look<'a> { n: &'a i32 }\nfn same<T>(x: T) -> T { x }\n")
LIST_ROUTE = "std::vector<Look<{}>>"
NAMED = ("concept observed<T> {\n  typename element;\n  int id(T source);\n};\n"
         "class Home {\npublic:\n  using Kind = Look<static>;\n#if target.os == \"never\"\n"
         "  using Placed = Look<static>;\n#else\n  using Placed = Look<static>;\n#endif\n  Home() {}\n};\n"
         "for concept observed<Home> {\n  using element = Look<static>;\n  int id(Home source) { return 1; }\n};\n"
         "using Near = Look<static>;\nusing Far = observed<Home>::element;\n"
         "void filled<T, U = Look<static>>(T x, U y) {}\n"
         "class Usual<T = Look<static>> {\npublic:\n  Usual() {}\n  void add(T x) mut {}\n};\n",
         "trait Observed { type Element; }\nstruct Home;\nimpl Observed for Home { type Element = Look<'static>; }\n"
         "type Near = Look<'static>;\ntype Far = <Home as Observed>::Element;\n"
         "fn filled<T, U>(x: T, y: U) {}\n"
         "struct Usual<T = Look<'static>> { held: Vec<T> }\n"
         "impl<T> Usual<T> { fn new() -> Self { Usual { held: vec![] } } fn add(&mut self, x: T) {} }\n")
# What a body does with `y`, where `@` is the lifetime it writes, and whether an exact match is needed.
WRITES = {
    "local": ("Look<@> q = y;", "let q: Look<'@> = y;", False),
    "local_reference": ("int&<@> q = y.n;", "let q: &'@ i32 = y.n;", False),
    "constructed": ("int n = Look<@>(y.n).n;", "let n = *(Look::<'@> { n: y.n }).n;", False),
    "type_argument": ("int n = same<Look<@>>(y).n;", "let n = *same::<Look<'@>>(y).n;", False),
    "element": (f"mut {LIST_ROUTE.format('@')} q{{}};\n  q.push_back(y);",
                "let mut q: Vec<Look<'@>> = vec![];\n  q.push(y);", False),
    "lambda_parameter": ("auto g = [](Look<@> q) { return 1; };\n  int n = g(y);",
                         "let g = |q: Look<'@>| 1;\n  let n = g(y);", False),
    "mut_container": (f"mut {LIST_ROUTE.format('@')}& q = y;\n  q.clear();",
                      "let q: &mut Vec<Look<'@>> = y;\n  q.clear();", True)}


def written_in_body() -> tuple[Route, ...]:
    """A lifetime written inside a body holds as one in a signature does (LC-3)."""
    routes = []
    for name, (gti, rust, exact) in WRITES.items():
        def body(suffix: str, wrong: bool, target: str, source: str, bound: str = "", name=name,
                 gti=gti, rust=rust, exact=exact) -> Route:
            x, u = f"Look<{source}>", f"Look<{chr(39)}{source}>"
            if exact:
                x, u = f"mut {LIST_ROUTE.format(source)}&", f"&mut Vec<{u}>"
            relation = f"{bound[0]}: '{bound[1]}" if bound else ""
            return uncalled(name + suffix, T(
                WRITTEN[0] + f"void write<lifetime a, lifetime b>({x} y)"
                + (f" requires outlives<{bound[0]}, {bound[1]}>" if bound else "")
                + f" {{\n  {gti.replace('@', target)}\n}}",
                WRITTEN[1] + f"fn write<'a, 'b>(y: {u})" + (f" where '{relation}" if bound else "")
                + f" {{\n  {rust.replace('@', target)}\n}}"),
                ("std.utility", "std.vector"), f"written_in_body.{name}" if wrong else "", owners=("int",))
        routes += [body("", False, "a", "a"), body("_unrelated", True, "a", "b"),
                   body("_static", False, "static", "static"), body("_not_static", True, "static", "b"),
                   body("_longer", exact, "a", "b", "ba"), body("_shorter", True, "a", "b", "ab")]
    # The body names a type that has `static` in it. The name is declared elsewhere.
    for name, gti, rust in (
            ("associated_argument", "int n = same<observed<Home>::element>(y).n;",
             "let n = *same::<<Home as Observed>::Element>(y).n;"),
            ("associated_local", "observed<Home>::element q = y;", "let q: <Home as Observed>::Element = y;"),
            ("associated_element", "mut std::vector<observed<Home>::element> q{};\n  q.push_back(y);",
             "let mut q: Vec<<Home as Observed>::Element> = vec![];\n  q.push(y);"),
            ("associated_alias", "int n = same<Far>(y).n;", "let n = *same::<Far>(y).n;"),
            ("alias_argument", "int n = same<Near>(y).n;", "let n = *same::<Near>(y).n;"),
            ("class_alias", "int n = same<Home::Kind>(y).n;", "let n = *same::<Near>(y).n;"),
            ("class_alias_in_if", "int n = same<Home::Placed>(y).n;", "let n = *same::<Near>(y).n;"),
            ("alias_called", "int n = Near(y.n).n;", "let n = *(Near { n: y.n }).n;"),
            ("class_default", "mut Usual<> q{};\n  q.add(y);", "let mut q: Usual = Usual::new();\n  q.add(y);")):
        for wrong in (False, True):
            source = "b" if wrong else "static"
            routes.append(uncalled(name + ("_not_static" if wrong else ""), T(
                WRITTEN[0] + NAMED[0] + f"void write<lifetime a, lifetime b>(Look<{source}> y) {{\n  {gti}\n}}",
                WRITTEN[1] + NAMED[1] + f"fn write<'a, 'b>(y: Look<'{source}>) {{\n  {rust}\n}}"),
                ("std.utility", "std.vector"), f"written_in_body.{name}" if wrong else "", owners=("int",)))
    # A default is not used for a type that an argument gives.
    for name, call in ("default_argument", "filled(1, y);"), ("default_argument_explicit", "filled<int>(1, y);"):
        for suffix, source in ("", "static"), ("_deduced", "b"):
            routes.append(uncalled(name + suffix, T(
                WRITTEN[0] + NAMED[0] + f"void write<lifetime a, lifetime b>(Look<{source}> y) {{\n  {call}\n}}",
                WRITTEN[1] + NAMED[1] + f"fn write<'a, 'b>(y: Look<'{source}>) {{\n  filled(1, y);\n}}"),
                ("std.utility", "std.vector"), "", owners=("int",)))
    # Alone in its class, an alias stands for the lifetime of the object.
    for wrong in (False, True):
        source = "b" if wrong else "a"
        routes.append(uncalled("own_alias_called" + ("_unrelated" if wrong else ""), T(
            WRITTEN[0] + "class Own<lifetime a> {\npublic:\n  using Same = Look<a>;\n  int&<a> held;\n"
            f"  Own(int&<a> held) : held(held) {{}}\n  void write<lifetime b>(Look<{source}> y) {{ int n = Same(y.n).n; }}\n}};",
            WRITTEN[1] + "struct Own<'a> { held: &'a i32 }\nimpl<'a> Own<'a> {\n"
            f"    fn write<'b>(&self, y: Look<'{source}>) {{ let n = *(Look::<'a> {{ n: y.n }}).n; }}\n}}"),
            ("std.utility", "std.vector"), "written_in_body.own_alias_called" if wrong else "", owners=("int",)))
    # The value with the wrong name leaves the function.
    for name, result, rust_result, gti, rust in (
            ("element_returned", LIST_ROUTE.format("a"), "Vec<Look<'a>>",
             f"mut {LIST_ROUTE.format('a')} q{{}};\n  q.push_back(y);\n  return q;",
             "let mut q: Vec<Look<'a>> = vec![];\n  q.push(y);\n  q"),
            ("type_argument_returned", "Look<a>", "Look<'a>", "return same<Look<a>>(y);", "same::<Look<'a>>(y)")):
        for suffix, source in (("", "a"), ("_unrelated", "b")):
            routes.append(uncalled(name + suffix, T(
                WRITTEN[0] + f"{result} write<lifetime a, lifetime b>(Look<{source}> y, Look<a> z) {{\n  {gti}\n}}",
                WRITTEN[1] + f"fn write<'a, 'b>(y: Look<'{source}>, z: Look<'a>) -> {rust_result} {{\n  {rust}\n}}"),
                ("std.utility", "std.vector"), f"written_in_body.{name}" if suffix else "", owners=("int",)))
    for name, back, wrong in (("shorter_returned", "q", True), ("shorter_unused", "y", False)):
        routes.append(uncalled(name, T(
            WRITTEN[0] + "Look<a> write<lifetime a, lifetime b>(Look<a> y) requires outlives<a, b> {\n"
            f"  Look<b> q = y;\n  return {back};\n}}",
            WRITTEN[1] + "fn write<'a, 'b>(y: Look<'a>) -> Look<'a> where 'a: 'b {\n"
            f"  let q: Look<'b> = y;\n  {back}\n}}"), ("std.utility",),
            "written_in_body.shorter_unused" if wrong else "", owners=("int",)))
    return tuple(routes)


BOOK = ("struct Part {\n  mut int n;\n  Part(int n) : n(n) {}\n};\n"
        "class Book {\npublic:\n  mut Part part;\n  Book() : part(Part(3)) {}\n"
        "  int&<a> pick<lifetime a>(int&<a> x) { return x; }\n"
        "  int&<a> operator()<lifetime a>(int&<a> x) { return x; }\n"
        "  int&<a> operator[]<lifetime a>(int&<a> x) { return x; }\n"
        "  int& shown() { return this.part.n; }\n  Part& piece() { return this.part; }\n"
        "  void grow() mut { this.part.n = 4; }\n};\n"
        "class Holds<lifetime w> {\n  mut Part&<w> target;\npublic:\n"
        "  Holds(mut Part&<w> target) : target(target) {}\n"
        "  int&<a> pick<lifetime a>(int&<a> x) mut { this.target.n = 4; return x; }\n};",
        "struct Part { n: i32 }\nstruct Book { part: Part }\nimpl Book {\n"
        "  fn new() -> Self { Book { part: Part { n: 3 } } }\n"
        "  fn pick<'a>(&self, x: &'a i32) -> &'a i32 { x }\n"
        "  fn shown(&self) -> &i32 { &self.part.n }\n  fn piece(&self) -> &Part { &self.part }\n"
        "  fn grow(&mut self) { self.part.n = 4; }\n}\n"
        "struct Holds<'w> { target: &'w mut Part }\nimpl<'w> Holds<'w> {\n"
        "  fn pick<'a>(&mut self, x: &'a i32) -> &'a i32 { self.target.n = 4; x }\n}")
BOOKS = "mut Book b{};\n  mut Book c{};", "let mut b = Book::new();\n  let mut c = Book::new();"
GROW = "b.grow();", "b.grow();"
# The call, and what changes the owner of its argument.
FROM_RECEIVER = {
    "field": ("b.pick(b.part.n)", "b.pick(&b.part.n)", GROW),
    "accessor": ("b.pick(b.shown())", "b.pick(b.shown())", GROW),
    "accessor_field": ("b.pick(b.piece().n)", "b.pick(&b.piece().n)", GROW),
    "call_operator": ("b(b.part.n)", "b.pick(&b.part.n)", GROW),
    "index_operator": ("b[b.part.n]", "b.pick(&b.part.n)", GROW),
    "moved": ("b.pick(b.shown())", "b.pick(b.shown())", ("Book moved = std::move(b);", "let moved = b;")),
    "other_object": ("b.pick(c.part.n)", "b.pick(&c.part.n)", ("c.grow();", "c.grow();")),
    "twice": ("c.pick(b.pick(b.part.n))", "c.pick(b.pick(&b.part.n))", GROW),
    "element": ("c.pick(all[0u64].part.n)", "c.pick(&all[0].part.n)", ("all.clear();", "all.clear();"))}


def scene(shape: str, name: str, functions: tuple[str, str], made: tuple[str, str],
          use: tuple[str, str], change: tuple[str, str], imports=("std.utility",)) -> tuple[Route, Route]:
    """`use` before `change`, which is right, and after it."""
    return tuple(variant(name + ("_changed" if wrong else ""), T(*functions), NONE, T(
        *("\n  ".join((made[i], *((change[i], use[i]) if wrong else (use[i], change[i])))) for i in (0, 1))),
        Pair("n", "n"), None, repeatable=False, inner=True, never=wrong, owners=("int",), holders=ONE,
        imports=imports, twin=f"{shape}.{name}" if wrong else "") for wrong in (False, True))


def from_receiver() -> tuple[Route, ...]:
    """The argument of a method belongs to the receiver, and the result borrows the argument."""
    routes = []
    for name, (gti, rust, change) in FROM_RECEIVER.items():
        extra = ("mut std::vector<Book> all{};\n  all.push_back(Book());\n  ",
                 "let mut all = vec![Book::new()];\n  ") if name == "element" else ("", "")
        routes += scene("from_receiver", name, BOOK, (
            f"{BOOKS[0]}\n  {extra[0]}int& kept = {gti};", f"{BOOKS[1]}\n  {extra[1]}let kept = {rust};"),
            ("int n = kept;", "let n = *kept;"), change, ("std.utility", "std.vector"))
    # The receiver may change while the result borrows another object.
    routes.append(variant("receiver_changes", T(*BOOK), NONE, T(
        f"{BOOKS[0]}\n  int& kept = b.pick(c.part.n);\n  b.grow();\n  int n = kept;",
        f"{BOOKS[1]}\n  let kept = b.pick(&c.part.n);\n  b.grow();\n  let n = *kept;"), Pair("n", "n"), None,
        repeatable=False, inner=True, owners=("int",), holders=ONE, imports=("std.utility", "std.vector")))
    for name, wrong, part in (("holds_other", False, "c"), ("holds_argument_owner", True, "b")):
        routes.append(variant(name, T(*BOOK), NONE, T(
            f"{BOOKS[0]}\n  mut Holds w = Holds(b.part);\n  int n = w.pick({part}.part.n);",
            f"{BOOKS[1]}\n  let mut w = Holds {{ target: &mut b.part }};\n  let n = *w.pick(&{part}.part.n);"),
            Pair("n", "n"), None, repeatable=False, inner=True, never=wrong, owners=("int",), holders=ONE,
            imports=("std.utility", "std.vector"), twin="from_receiver.holds_other" if wrong else ""))
    return tuple(routes)


WHOLE = ("struct Whole {\n  mut int left = 1;\n  mut int right = 5;\n  Whole() = default;\n"
         "  int& value() { return this.right; }\n  mut int& slot() mut { return this.right; }\n"
         "  void add() mut { this.right = 6; }\n};\nmut int total = 1;\nmut Whole whole{};\n"
         "int&<a> same<lifetime a>(int&<a> x) { return x; }",
         "struct Whole { left: i32, right: i32 }\nimpl Whole {\n  fn value(&self) -> &i32 { &self.right }\n"
         "  fn slot(&mut self) -> &mut i32 { &mut self.right }\n  fn add(&mut self) { self.right = 6; }\n}\n"
         "fn same<'a>(x: &'a i32) -> &'a i32 { x }")
READ, WRITE = ("int n = kept;", "let n = *kept;"), ("kept = 3;\n  int n = 1;", "*kept = 3;\n  let n = 1;")
ADD, SET = ("whole.add();", "whole.add();"), ("total = 4;", "total = 4;")


def global_alias() -> tuple[Route, ...]:
    """A local reference to a global, which then changes."""
    routes = []
    for name, gti, rust, use, change in (
            ("shared", "int& kept = total;", "let kept = &total;", READ, SET),
            ("exclusive", "mut int& kept = total;", "let kept = &mut total;", WRITE, SET),
            ("field", "int& kept = whole.right;", "let kept = &whole.right;", READ, ADD),
            ("field_exclusive", "mut int& kept = whole.right;", "let kept = &mut whole.right;", WRITE, ADD),
            ("passed", "int& kept = same(total);", "let kept = same(&total);", READ, SET),
            ("method", "int& kept = whole.value();", "let kept = whole.value();", READ, ADD),
            ("mut_method", "mut int& kept = whole.slot();", "let kept = whole.slot();", WRITE, ADD),
            ("reborrowed", "int& first = whole.value();\n  int& kept = same(first);",
             "let first = whole.value();\n  let kept = same(first);", READ, ADD)):
        routes += scene("global_alias", name, WHOLE, (
            gti, "let mut total = 1;\n  let mut whole = Whole { left: 1, right: 5 };\n  " + rust), use, change, ())
    return tuple(routes)


LOOKS = ("class Look<lifetime a> {\npublic:\n  int&<a> n;\n  Look(int&<a> n) : n(n) {}\n"
         "  int&<a> held() { return this.n; }\n  Look<a> again() { return Look<a>(this.n); }\n};\n"
         "class Outer<lifetime a> {\npublic:\n  Look<a> look;\n  Outer(Look<a> look) : look(look) {}\n"
         "  Look<a> inner() { return this.look; }\n};\n"
         "int&<a> through<lifetime a>(Look<a>& x) { return x.n; }",
         "#[derive(Clone, Copy)]\nstruct Look<'a> { n: &'a i32 }\nimpl<'a> Look<'a> {\n"
         "  fn held(&self) -> &'a i32 { self.n }\n  fn again(&self) -> Look<'a> { Look { n: self.n } }\n}\n"
         "struct Outer<'a> { look: Look<'a> }\nimpl<'a> Outer<'a> { fn inner(&self) -> Look<'a> { self.look } }\n"
         "fn through<'a>(x: &Look<'a>) -> &'a i32 { x.n }")
# An object that lives for one expression and holds a borrow, which the result keeps.
FROM_TEMPORARY = {
    "method": ("Look(own).held()", "Look { n: &own }.held()"),
    "argument": ("through(Look(own))", "through(&Look { n: &own })"),
    "field": ("Look(own).n", "Look { n: &own }.n"),
    "chain": ("Look(own).again().held()", "Look { n: &own }.again().held()"),
    "nested": ("Outer(Look(own)).inner().held()", "Outer { look: Look { n: &own } }.inner().held()"),
    "nested_argument": ("through(Outer(Look(own)).look)", "through(&Outer { look: Look { n: &own } }.look)")}


CELLS = ("class Cells<lifetime a> {\npublic:\n  mut int&<a> slot;\n  mut int own = 5;\n"
         "  Cells(mut int&<a> slot) : slot(slot) {}\n  mut int& reach() mut { return this.slot; }\n"
         "  mut int& part() mut { return this.own; }\n  void touch() mut { this.slot = 6; this.own = 7; }\n};\n"
         "class Rack<lifetime a> {\npublic:\n  mut Cells<a> cells;\n  Rack(mut Cells<a> cells) : cells(std::move(cells)) {}\n"
         "  mut int& reach() mut { return this.cells.reach(); }\n  void touch() mut { this.cells.touch(); }\n};\n"
         "mut int&<b> reach<lifetime a, lifetime b>(mut Cells<a>&<b> x) requires outlives<a, b> { return x.slot; }",
         "struct Cells<'a> { slot: &'a mut i32, own: i32 }\nimpl<'a> Cells<'a> {\n"
         "  fn reach(&mut self) -> &mut i32 { self.slot }\n  fn part(&mut self) -> &mut i32 { &mut self.own }\n"
         "  fn touch(&mut self) { *self.slot = 6; self.own = 7; }\n}\n"
         "struct Rack<'a> { cells: Cells<'a> }\nimpl<'a> Rack<'a> {\n"
         "  fn reach(&mut self) -> &mut i32 { self.cells.reach() }\n  fn touch(&mut self) { self.cells.touch(); }\n}\n"
         "fn reach<'a, 'b>(x: &'b mut Cells<'a>) -> &'b mut i32 { x.slot }")
IN_CELLS = ("mut Cells c = Cells(own);", "let mut c = Cells { slot: &mut own, own: 5 };")
IN_RACK = ("mut Rack c = Rack(Cells(own));", "let mut c = Rack { cells: Cells { slot: &mut own, own: 5 } };")
TOUCH = "c.touch();", "c.touch();"
# A `mut` result from an object that itself holds a `mut` borrow, and what then changes.
FROM_HOLDER = {
    "slot": (IN_CELLS, "c.reach()", TOUCH), "part": (IN_CELLS, "c.part()", TOUCH),
    "function": (IN_CELLS, "reach(@c)", TOUCH), "nested": (IN_RACK, "c.reach()", TOUCH),
    "nested_field": (IN_RACK, "c.cells.reach()", TOUCH), "nested_function": (IN_RACK, "reach(@c.cells)", TOUCH),
    "owner": (IN_CELLS, "c.reach()", ("own = 8;", "own = 8;")),
    "nested_owner": (IN_RACK, "c.reach()", ("own = 8;", "own = 8;"))}


def from_holder() -> tuple[Route, ...]:
    routes = []
    for name, (made, call, change) in FROM_HOLDER.items():
        routes += scene("from_holder", name, CELLS, (
            f"mut int own = 1;\n  {made[0]}\n  mut int& kept = {call.replace('@', '')};",
            f"let mut own = 1;\n  {made[1]}\n  let kept = {call.replace('@', '&mut ')};"), WRITE, change)
    return tuple(routes)


MANY = ("enum class Many<lifetime a, lifetime b> { none, some(int first, int&<a> second, int third, int&<b> fourth) };\n",
        "enum Many<'a, 'b> { None, Some(i32, &'a i32, i32, &'b i32) }\n")


def payload_position() -> tuple[Route, ...]:
    """A payload has several fields, and each borrow has its own lifetime."""
    routes = []
    for place, held, other, taken in (("second", "a", "b", "one"), ("fourth", "b", "a", "two")):
        gti = (f"int&<{held}> take<lifetime a, lifetime b>(Many<a, b>& x, int&<{held}> z) {{\n"
               "  switch (x) {\n    case Many<a, b>::none: return z;\n"
               "    case Many<a, b>::some(first, one, third, two): return $;\n  }\n}")
        rust = (f"fn take<'a, 'b>(x: &Many<'a, 'b>, z: &'{held} i32) -> &'{held} i32 {{\n"
                "  match x { Many::None => z, Many::Some(first, one, third, two) => $ }\n}")
        for name, result in ((place, taken), (f"{place}_mixed_up", "two" if taken == "one" else "one")):
            routes.append(uncalled(name, T(MANY[0] + gti.replace("$", result), MANY[1] + rust.replace("$", result)),
                                   (), f"payload_position.{place}" if result != taken else "", owners=("int",)))
        functions = MANY[0] + gti.replace("$", taken), MANY[1] + rust.replace("$", taken)
        made = ("mut int left = 1;\n  mut int right = 2;\n  int zero = 0;\n"
                "  Many<_, _> many = Many<_, _>::some(7, left, 8, right);\n  int& kept = take(many, zero);",
                "let mut left = 1;\n  let mut right = 2;\n  let zero = 0;\n"
                "  let many = Many::Some(7, &left, 8, &right);\n  let kept = take(&many, &zero);")
        owner, free = ("left", "right") if place == "second" else ("right", "left")
        routes += scene("payload_position", f"{place}_kept", functions, made, READ,
                        (f"{owner} = 4;", f"{owner} = 4;"), ())
        routes.append(replace(scene("payload_position", f"{place}_kept", functions, made, READ,
                                    (f"{free} = 4;", f"{free} = 4;"), ())[1],
                              name=f"{place}_other_changed", never=False, twin=""))
    return tuple(routes)


# A range loop whose cursor gives disjoint elements: one element is kept after its step.
MARKS = ("class Mark<lifetime a> {\npublic:\n  int&<a> n;\n  Mark(int&<a> n) : n(n) {}\n};\n"
         "class Ends {\npublic:\n  Ends() = default;\n};\n"
         "[[unsafe_disjoint]] class Walk<lifetime a> {\n  mut int&<a> one;\n  mut int&<a> two;\n"
         "  mut int step = 0;\npublic:\n  Walk(mut int&<a> one, mut int&<a> two) : one(one), two(two) {}\n"
         "  int& operator*() { if (this.step == 0) { return this.one; } return this.two; }\n"
         "  mut int& operator*() mut { if (this.step == 0) { return this.one; } return this.two; }\n"
         "  void operator++() mut { this.step += 1; }\n  bool operator!=(Ends end) { return this.step != 2; }\n};\n"
         "class Both {\npublic:\n  mut int one = 1;\n  mut int two = 2;\n  Both() = default;\n"
         "  Walk<_> begin_mut() mut { return Walk<_>(this.one, this.two); }\n  Ends end() { return Ends(); }\n"
         "  void change() mut { this.one = 7; }\n};\n"
         "void eat_list(std::vector<int> v) {}\nvoid eat_both(Both v) {}",
         "struct Both { one: i32, two: i32 }\nimpl Both {\n"
         "  fn iter_mut(&mut self) -> std::array::IntoIter<&mut i32, 2> { [&mut self.one, &mut self.two].into_iter() }\n"
         "  fn change(&mut self) { self.one = 7; }\n}\n#[derive(Clone, Copy)]\nstruct Mark<'a> { n: &'a i32 }\n"
         "fn eat_list(_v: Vec<i32>) {}\nfn eat_both(_v: Both) {}")
WALKED = {
    "vector": ("mut std::vector<int> all{};\n  all.push_back(1);\n  all.push_back(2);", "let mut all = vec![1, 2];",
               ("all.push_back(3);", "all.push(3);"), "eat_list"),
    "cursor": ("mut Both all{};", "let mut all = Both { one: 1, two: 2 };",
               ("all.change();", "all.change();"), "eat_both"),
}
KEPT_MARK = "int zero = 0;\n  mut Mark<_> kept = Mark<_>(zero);", "let zero = 0;\n  let mut kept = Mark { n: &zero };"
EACH = ("for (mut int& x : all) { x += 1; kept = Mark<_>(x); }", "for x in all.iter_mut() { *x += 1; kept = Mark { n: x }; }")
READ_MARK = ("int n = kept.n;", "let n = *kept.n;")


def disjoint_cursor() -> tuple[Route, ...]:
    routes = []
    for kind, (gti, rust, change, eat) in WALKED.items():
        def route(name: str, texts: tuple[str, str], wrong: bool = False, made=(gti, rust), start=KEPT_MARK) -> None:
            routes.append(variant(f"{kind}_{name}", T(*MARKS), NONE, T(
                f"{made[0]}\n  {start[0]}\n  {texts[0]}", f"{made[1]}\n  {start[1]}\n  {texts[1]}"),
                Pair("n", "n"), None, repeatable=False, inner=True, never=wrong, owners=("int",), holders=ONE,
                imports=("std.utility", "std.vector"), twin=f"disjoint_cursor.{kind}_kept" if wrong else ""))

        def after(name: str, change: tuple[str, str], wrong: bool = True) -> None:
            route(name, tuple("\n  ".join((EACH[i], change[i], READ_MARK[i])) for i in (0, 1)), wrong)
        after("kept", ("", ""), False)
        route("read_then_changed", tuple("\n  ".join((EACH[i], READ_MARK[i], change[i])) for i in (0, 1)))
        route("read_in_later_step", (
            "mut int n = 0;\n  for (mut int& x : all) { x += 1; n += kept.n; kept = Mark<_>(x); }",
            "let mut n = 0;\n  for x in all.iter_mut() { *x += 1; n += *kept.n; kept = Mark { n: x }; }"))
        route("all_kept", (
            "mut std::vector<Mark<_>> marks{};\n  for (mut int& x : all) { x += 1; marks.push_back(Mark<_>(x)); }\n"
            "  int n = marks[0u64].n;",
            "let mut marks = vec![];\n  for x in all.iter_mut() { *x += 1; marks.push(Mark { n: x }); }\n"
            "  let n = *marks[0].n;"))
        after("changed", change)
        after("moved", (f"{eat}(std::move(all));", f"{eat}(all);"))
        after("walked_again", ("for (mut int& x : all) { x += 1; }", "for x in all.iter_mut() { *x += 1; }"))
        route("dropped", (f"{{\n  {gti}\n  {EACH[0]}\n  }}\n  {READ_MARK[0]}",
                          f"{{\n  {rust}\n  {EACH[1]}\n  }}\n  {READ_MARK[1]}"), True, ("", ""))
        route("same_element_changed", (
            "mut int n = 0;\n  for (mut int& x : all) { kept = Mark<_>(x); x += 1; n += kept.n; }",
            "let mut n = 0;\n  for x in all.iter_mut() { kept = Mark { n: x }; *x += 1; n += *kept.n; }"), True)
        # The loop is a statement of an outer loop, so the second round walks the range again.
        route("in_outer_loop", (
            "mut int n = 0;\n  for (mut int i = 0; i < 2; ++i) { for (mut int& x : all) { x += 1; n += kept.n; "
            "kept = Mark<_>(x); } }",
            "let mut n = 0;\n  for _ in 0..2 { for x in all.iter_mut() { *x += 1; n += *kept.n; "
            "kept = Mark { n: x }; } }"), True)
    return tuple(routes)


# A stored callable owns a list of borrows (#1455). RFC 0021 (LC-9) wants them to be `static`,
# so the Rust types say it, and an owner that lives longer than the callable is refused as well.
LONG_TEXT = "a text that is long enough to need the heap"
OWNED_LISTS = {
    "text": ("std::string_view", "&'a str", f'std::string owner{{"{LONG_TEXT}"}};', f'let owner = String::from("{LONG_TEXT}");',
             "std::string&", "&'a String", "owner.view()", "owner.as_str()",
             f'x == "{LONG_TEXT}" ? 1 : 0', f'(x == "{LONG_TEXT}") as i32'),
    "reference": ("Item<_>", "Item<'a>", "int owner = 1;", "let owner = 1;", "int&", "&'a i32", "Item<_>(owner)",
                  "Item { n: OWNER }", "x.n", "*x.n")}


def owned_list(kind: str) -> tuple[Route, ...]:
    item, rust_item, made, rust_made, taken, rust_taken, value, rust_value, read, rust_read = OWNED_LISTS[kind]
    field = item.replace("<_>", "")
    always, rust_always = ((f'"{LONG_TEXT}"',) * 2 if kind == "text" else ("Item<_>(always)", "Item { n: &ALWAYS }"))
    functions = (
        "int always = 1;\nclass Item<lifetime a> {\npublic:\n  int&<a> n;\n  Item(int&<a> n) : n(n) {}\n};\n"
        f"int first(std::vector<{item}>& list) {{ return look(list[0u64]); }}\n"
        f"struct Items {{\n  mut std::vector<{field}> list{{}};\n  Items() = default;\n"
        "  int good() { return first(this.list); }\n};\n"
        "struct Keep {\n  mut $F call{};\n  Keep() = default;\n};\n",
        "static ALWAYS: i32 = 1;\n#[derive(Clone, Copy)]\nstruct Item<'a> { n: &'a i32 }\n"
        f"fn first<'a>(list: &Vec<{rust_item}>) -> i32 {{ look(list[0]) }}\n"
        f"struct Items<'a> {{ list: Vec<{rust_item}> }}\n"
        "impl<'a> Items<'a> { fn good(&self) -> i32 { first(&self.list) } }\n"
        "struct Keep { call: Box<dyn Fn() -> i32 + 'static> }\n")
    functions = (functions[0].replace("int first(", f"int look({item} x) {{ return {read}; }}\nint first(", 1),
                 functions[1].replace("fn first<", f"fn look<'a>(x: {rust_item}) -> i32 {{ {rust_read} }}\nfn first<", 1))
    captures = {
        "borrow": ("std::function<int()>", "\n  auto one = list[0u64];", "[one]() -> int { return look(one); }",
                   "{ let one = list[0]; move || look(one) }"),
        "moved": ("std::move_only_function<int()>", "", "[list = std::move(list)]() -> int { return first(list); }",
                  "move || first(&list)"),
        "in_struct": ("std::move_only_function<int()>", "\n  mut Items box{};\n  box.list = std::move(list);",
                      "[box = std::move(box)]() -> int { return box.good(); }", "move || held.good()")}
    routes = []
    for how, (call, more, closure, rust_closure) in captures.items():
        rust_more = "\n  let held = Items { list };" if how == "in_struct" else ""

        def fill(borrow: str, rust_borrow: str) -> tuple[str, str]:
            return (f"mut std::vector<{item}> list{{}};\n  list.push_back({borrow});{more}",
                    f"let mut list = vec![];\n  list.push({rust_borrow});{rust_more}")
        places = {
            "local": (f"mut {call} call{{}};", "let mut call: Box<dyn Fn() -> i32 + 'static> = Box::new(|| 0);",
                      f"call = {call}({closure});", f"call = Box::new({rust_closure});", "call()", "call()"),
            "field": ("mut Keep keep{};", "let mut keep = Keep { call: Box::new(|| 0) };",
                      f"keep.call = {call}({closure});", f"keep.call = Box::new({rust_closure});",
                      "keep.call()", "(keep.call)()"),
            "container": (f"mut std::vector<{call}> calls{{}};", "let mut calls: Vec<Box<dyn Fn() -> i32 + 'static>> = vec![];",
                          f"calls.push_back({call}({closure}));", f"calls.push(Box::new({rust_closure}));",
                          "calls[0u64]()", "calls[0]()"),
            "returned": (f"mut {call} call{{}};", "let mut call: Box<dyn Fn() -> i32 + 'static> = Box::new(|| 0);",
                         "call = make(owner);", "call = make(&owner);", "call()", "call()")}
        for place, (start, rust_start, store, rust_store, use, rust_use) in places.items():
            name = f"{kind}_{how}_{place}"
            for borrowed in ("", "_longer", "_ended"):
                parts = [functions[0].replace("$F", call), functions[1]]
                values = (value, rust_value) if borrowed else (always, rust_always)
                body = [f"{part}\n  {line}" for part, line in zip(
                    fill(values[0], values[1].replace("OWNER", "&owner")), (store, rust_store))]
                if place == "returned":
                    inside = fill(values[0], values[1].replace("OWNER", "owner"))
                    parts[0] += (f"{call} make({f'{taken} owner' if borrowed else ''}) {{\n  {inside[0]}\n"
                                 f"  return {call}({closure});\n}}\n")
                    parts[1] += (f"fn make<'a>({f'owner: {rust_taken}' if borrowed else ''})"
                                 f" -> Box<dyn Fn() -> i32 + 'static> {{\n  {inside[1]}\n"
                                 f"  Box::new({rust_closure})\n}}\n")
                    body = [store, rust_store] if borrowed else ["call = make();"] * 2
                texts = [f"{first}\n  {{\n  {own}\n  {rest}\n  }}" if borrowed == "_ended"
                         else f"{own if borrowed else ''}\n  {first}\n  {rest}"
                         for first, own, rest in zip((start, rust_start), (made, rust_made), body)]
                routes.append(variant(name + borrowed, T(*parts), NONE, T(
                    f"{texts[0]}\n  int n = {use};", f"{texts[1]}\n  let n = {rust_use};"), Pair("n", "n"), None,
                    repeatable=False, inner=True, never=bool(borrowed), owners=("int",), holders=ONE,
                    imports=("std.functional", "std.string", "std.string_view", "std.utility", "std.vector"),
                    twin=f"callable_owns_list.{name}" if borrowed else ""))
    return tuple(routes)


STEPS = ("class Look<lifetime a> {\npublic:\n  int&<a> n;\n  int own = 5;\n  Look(int&<a> n) : n(n) {}\n};\n",
         "struct Look<'a> { n: &'a i32, own: i32 }\n")


def two_steps() -> tuple[Route, ...]:
    """The signature says `c: b` and `b: a`, from which `c: a` follows."""
    def body(name: str, result: tuple[str, str], bounds: str, wrong: str = "", h=("Look<c>&", "&Look<'c>")):
        pairs = bounds.split()
        return uncalled(name, T(
            STEPS[0] + f"int&<a> last<lifetime a, lifetime b, lifetime c>(int&<a> x, int&<b> y, {h[0]} h)"
            f" requires {' && '.join(f'outlives<{p[0]}, {p[1]}>' for p in pairs)} {{ return {result[0]}; }}",
            STEPS[1] + f"fn last<'a, 'b, 'c>(x: &'a i32, y: &'b i32, h: {h[1]}) -> &'a i32"
            f" where {', '.join(f'{chr(39)}{p[0]}: {chr(39)}{p[1]}' for p in pairs)} {{ {result[1]} }}"),
            (), f"two_steps.{wrong}" if wrong else "", owners=("int",))
    held, own = ("h.n", "h.n"), ("h.own", "&h.own")
    tied = ("Look<c>&<c>", "&'c Look<'c>")
    routes = [body("held", held, "ba cb"), body("held_first_missing", held, "cb", "held"),
              body("held_second_missing", held, "ba", "held"), body("held_backwards", held, "ab bc", "held"),
              body("own_part", own, "ba cb", h=tied), body("own_part_untied", own, "ba cb", "own_part"),
              body("own_part_missing", own, "ba", "own_part", tied)]
    functions = (STEPS[0] + "int&<a> last<lifetime a, lifetime b, lifetime c>(int&<a> x, int&<b> y, Look<c>& h)"
                 " requires outlives<b, a> && outlives<c, b> { return h.n; }",
                 STEPS[1] + "fn last<'a, 'b, 'c>(x: &'a i32, y: &'b i32, h: &Look<'c>) -> &'a i32"
                 " where 'b: 'a, 'c: 'b { h.n }")
    for name, owner in (("called", "third"), ("called_middle", "second")):
        routes += scene("two_steps", name, functions, (
            "int first = 1;\n  mut int second = 2;\n  mut int third = 3;\n  Look h = Look(third);\n"
            "  int& kept = last(first, second, h);",
            "let first = 1;\n  let mut second = 2;\n  let mut third = 3;\n"
            "  let h = Look { n: &third, own: 5 };\n  let kept = last(&first, &second, &h);"),
            ("int n = kept;", "let n = *kept;"), (f"{owner} = 4;", f"{owner} = 4;"), ())
    return tuple(routes)


# How a member of a class says that two lifetimes are related: in GTI and in Rust, `@` is the
# relation, and then the call by its caller. A polymorphic method cannot (GTI-S2049),
# and the result of an arithmetic operator cannot borrow.
OWED = {
    "method": ("Seen<$2> get<lifetime b>(int&<b> x) requires @ { return $V; }",
               "fn get<'b>(&self, x: &'b i32) -> Seen<'$2> where @ { $V }", "o.get(x)", "o.get(x)"),
    "mut_method": ("Seen<$2> get<lifetime b>(int&<b> x) mut requires @ { this.count = 1; return $V; }",
                   "fn get<'b>(&mut self, x: &'b i32) -> Seen<'$2> where @ { self.count = 1; $V }",
                   "o.get(x)", "o.get(x)"),
    "index": ("Seen<$2> operator[]<lifetime b>(int&<b> x) requires @ { return $V; }",
                 "fn at<'b>(&self, x: &'b i32) -> Seen<'$2> where @ { $V }", "o[x]", "o.at(x)"),
    "call_operator": ("Seen<$2> operator()<lifetime b>(int&<b> x) requires @ { return $V; }",
                      "fn call<'b>(&self, x: &'b i32) -> Seen<'$2> where @ { $V }", "o(x)", "o.call(x)"),
    "static_method": ("static Seen<$2> get<lifetime b>(Link<a>& o, int&<b> x) requires @ { return $V; }",
                      "fn get<'b>(o: &Link<'a>, x: &'b i32) -> Seen<'$2> where @ { $V }",
                      "Link<a>::get(o, x)", "Link::<'a>::get(o, x)"),
}


def owed_relation() -> tuple[Route, ...]:
    """A member relates its own lifetime to one of its class, and its caller has to do the same."""
    routes = []
    def caller(name: str, before: tuple[str, str], call: tuple[str, str], mut: bool, relation: str,
               result: str) -> None:
        for suffix, said in (("", relation), ("_missing", ""), ("_backwards", relation[::-1])):
            gti = f" requires outlives<{said[0]}, {said[1]}>" if said else ""
            rust = f" where '{said[0]}: '{said[1]}" if said else ""
            routes.append(uncalled(name + suffix, T(
                f"{before[0]}\nSeen<{result}> use<lifetime a, lifetime b>({'mut ' if mut else ''}Link<a>& o, int&<b> x)"
                f"{gti} {{ return {call[0]}; }}",
                f"{before[1]}\nfn use_<'a, 'b>(o: &{'mut ' if mut else ''}Link<'a>, x: &'b i32) -> Seen<'{result}>"
                f"{rust} {{ {call[1]} }}"), (), f"owed_relation.{name}" if suffix else "", owners=("int",)))
    # The class outlives the argument that comes back, or the argument is the link that comes back.
    for way, relation, result, value, rust_value in (
            ("shorter_own", "ab", "b", "Seen<_>(x)", "Seen { value: x }"),
            ("longer_own", "ba", "a", "Seen<_>(x)", "Seen { value: x }"),
            ("link_returned", "ab", "b", "Seen<_>(this.link)", "Seen { value: self.link }")):
        gti_bound, rust_bound = f"outlives<{relation[0]}, {relation[1]}>", f"'{relation[0]}: '{relation[1]}"
        for name, (gti, rust, call, rust_call) in OWED.items():
            if name == "static_method" and way == "link_returned":
                value, rust_value = "Seen<_>(o.link)", "Seen { value: o.link }"
            member, rust_member = (
                text.replace("$2", result).replace("@", bound).replace("$V", made)
                for text, bound, made in ((gti, gti_bound, value), (rust, rust_bound, rust_value)))
            caller(f"{name}_{way}", (
                "struct Seen<lifetime a> { int&<a> value; Seen(int&<a> value) : value(value) {} };\n"
                "class Link<lifetime a> {\npublic:\n  int&<a> link;\n  mut int count = 0;\n"
                f"  Link(int&<a> link) : link(link) {{}}\n  {member}\n}};",
                "struct Seen<'a> { value: &'a i32 }\nstruct Link<'a> { link: &'a i32, count: i32 }\n"
                f"impl<'a> Link<'a> {{ {rust_member} }}"), (call, rust_call), name == "mut_method", relation, result)
    # A constructor that relates the lifetimes of its class.
    caller("constructor", (
        "class Link<lifetime a> {\npublic:\n  int&<a> link;\n  Link(int&<a> link) : link(link) {}\n};\n"
        "class Seen<lifetime b> {\npublic:\n  int&<b> value;\n"
        "  Seen<lifetime a>(Link<a>& o, int&<b> x) requires outlives<a, b> : value(x) {}\n};",
        "struct Link<'a> { link: &'a i32 }\nstruct Seen<'b> { value: &'b i32 }\n"
        "impl<'b> Seen<'b> { fn new<'a>(o: &Link<'a>, x: &'b i32) -> Self where 'a: 'b { Seen { value: x } } }"),
        ("Seen<_>(o, x)", "Seen::new(o, x)"), False, "ab", "b")
    return tuple(routes)


GETTER = (
    "struct Num<lifetime a> {\n  int&<a> value;\n  Num(int&<a> value) : value(value) {}\n};\n"
    "concept made<T> { T make(int& from); };\n"
    "for <lifetime a> concept made<Num<a>> {\n  Num make(int& from) { return Num(from); }\n};\n"
    "struct Two<A> {\n  A first;\n  int second;\n  Two(A first, int second) : first(first), second(second) {}\n};\n"
    "class Cell<T> {\n  mut T item;\npublic:\n  Cell(T item) : item(item) {}\n"
    "  void set(T next) mut { this.item = next; }\n  T& peek() { return this.item; }\n};\n"
    "class Source<T> {\n  mut int own = 1;\n  T held;\npublic:\n  Source(T held) : held(held) {}\n"
    "  void add() mut { this.own = 8; }\n$METHODS};\n"
    "void mix<T>(mut Cell<T>& to, Source<T>& from)$NEEDS { to.set(from.get()); }",
    "#[derive(Clone, Copy)]\nstruct Num<'a> { value: &'a i32 }\n"
    "trait Made<'s> { fn make(from: &'s i32) -> Self; }\n"
    "impl<'a> Made<'a> for Num<'a> { fn make(from: &'a i32) -> Self { Num { value: from } } }\n"
    "struct Two<A> { first: A, second: i32 }\nstruct Cell<T> { item: T }\n"
    "impl<T> Cell<T> {\n  fn set(&mut self, next: T) { self.item = next; }\n  fn peek(&self) -> &T { &self.item }\n}\n"
    "struct Source<T> { own: i32, held: T }\nimpl<T: Copy> Source<T> {\n  fn add(&mut self) { self.own = 8; }\n$METHODS}\n"
    "fn mix<'s, T: Copy$NEEDS>(to: &mut Cell<T>, from: &'s Source<T>) { to.set(from.get()); }")
BRANCH = "    if constexpr (std::meta::type_of<T>().is_struct()) { return $; } else { return %; }\n"
# The name, what `get` and its helper do, whether a concept is required, and the same in Rust.
GETTERS = (
    ("branch", "  T get() {\n" + BRANCH.replace("$", "T(this.own)").replace("%", "this.held") + "  }\n", False,
     "  fn get<'s>(&'s self) -> T where T: Made<'s> { T::make(&self.own) }\n"),
    ("branch_in_local", "  T get() {\n    T kept = this.raw();\n    return kept;\n  }\n  T raw() {\n"
     + BRANCH.replace("$", "T(this.own)").replace("%", "this.held") + "  }\n", False,
     "  fn get<'s>(&'s self) -> T where T: Made<'s> { let kept = self.raw(); kept }\n"
     "  fn raw<'s>(&'s self) -> T where T: Made<'s> { T::make(&self.own) }\n"),
    ("branch_in_pair", "  T get() { return this.raw().first; }\n  Two<T> raw() {\n"
     + BRANCH.replace("$", "Two<T>(T(this.own), 1)").replace("%", "Two<T>(this.held, 1)") + "  }\n", False,
     "  fn get<'s>(&'s self) -> T where T: Made<'s> { self.raw().first }\n"
     "  fn raw<'s>(&'s self) -> Two<T> where T: Made<'s> { Two { first: T::make(&self.own), second: 1 } }\n"),
    ("concept", "  T get() requires made<T> { return made<T>::make(this.own); }\n", True,
     "  fn get<'s>(&'s self) -> T where T: Made<'s> { T::make(&self.own) }\n"),
    ("concept_in_getter", "  T get() requires made<T> { return this.raw(); }\n"
     "  T raw() requires made<T> { return made<T>::make(this.own); }\n", True,
     "  fn get<'s>(&'s self) -> T where T: Made<'s> { self.raw() }\n"
     "  fn raw<'s>(&'s self) -> T where T: Made<'s> { T::make(&self.own) }\n"),
    ("stored", "  T get() { return this.held; }\n", False, "  fn get(&self) -> T { self.held }\n"))
# The getter fills a local list, which builds the `T` from an object that borrows. No branch is needed.
FILLED = ("struct Held<lifetime a> {\n  Num<a> number;\n  Held(Num<a> number) : number(number) {}\n};\n"
          "void fill<std::vector_element T, U>(mut std::vector<T>& list, U value) { list.emplace_back(value); }\n"
          "class Keeper<std::vector_element T> {\n  mut std::vector<T> list{};\npublic:\n  Keeper() = default;\n"
          "  void add<U>(U value) mut { this.list.emplace_back(value); }\n  T& first() { return this.list[0u64]; }\n};\n",
          "#[derive(Clone, Copy)]\nstruct Held<'a> { number: Num<'a> }\n"
          "impl<'a> Made<'a> for Held<'a> { fn make(from: &'a i32) -> Self { Held { number: Num { value: from } } } }\n"
          "fn fill<T>(list: &mut Vec<T>, value: T) { list.push(value); }\nstruct Keeper<T> { list: Vec<T> }\n"
          "impl<T> Keeper<T> {\n  fn add(&mut self, value: T) { self.list.push(value); }\n"
          "  fn first(&self) -> &T { &self.list[0] }\n}\n")
NEW_LIST = "mut std::vector<T> list{}; ", "let mut list = vec![]; "
FILLERS = (
    ("filled", NEW_LIST[0] + "list.emplace_back($); T kept = list[0u64]; return kept;", NEW_LIST[1] + "list.push(%); list[0]"),
    ("filled_by_function", NEW_LIST[0] + "fill(list, $); T kept = list[0u64]; return kept;", NEW_LIST[1] + "fill(&mut list, %); list[0]"),
    ("filled_by_object", "mut Keeper<T> keeper{}; keeper.add($); T kept = keeper.first(); return kept;",
     "let mut keeper = Keeper { list: vec![] }; keeper.add(%); *keeper.first()"))


def generic_getter() -> tuple[Route, ...]:
    """A getter whose result is `T` makes one from its own object, and the result is kept elsewhere (#1481)."""
    routes = []
    for name, methods, needs, rust_methods in GETTERS:
        functions = (GETTER[0].replace("$METHODS", methods).replace("$NEEDS", " requires made<T>" if needs else ""),
                     GETTER[1].replace("$METHODS", rust_methods).replace("$NEEDS", "" if name == "stored" else " + Made<'s>"))
        made = ("int number = 1;\n  mut Cell<Num<_>> to = Cell<Num<_>>(Num<_>(number));\n"
                "  mut Source<Num<_>> from = Source<Num<_>>(Num<_>(number));\n  mix(to, from);",
                "let number = 1;\n  let mut to = Cell { item: Num { value: &number } };\n"
                "  let mut from = Source { own: 1, held: Num { value: &number } };\n  mix(&mut to, &from);")
        pair = scene("generic_getter", name, functions, made, ("int n = to.peek().value;", "let n = *to.peek().value;"),
                     ("from.add();", "from.add();"), ("std.meta",))
        if name == "stored":  # the result borrows `number`, so the change is right too
            pair = pair[0], replace(pair[1], never=False, twin="")
        routes += pair
    for name, gti, rust in FILLERS:
        for suffix, value, rust_value in (("", "Num(this.own)", "T::make(&self.own)"), ("_stored", "this.held", "self.held")):
            own = not suffix
            needs = " where T: Made<'s>" if own else ""
            functions = [text.replace("$NEEDS", need).replace("$METHODS", get) for text, need, get in zip(
                GETTER, ("", " + Made<'s>" if own else ""),
                (f"  T get() {{ {gti.replace('$', value)} }}\n",
                 f"  fn get<'s>(&'s self) -> T{needs} {{ {rust.replace('%', rust_value)} }}\n"))]
            functions = (functions[0].replace("class Cell<T>", FILLED[0] + "class Cell<T>")
                         .replace("class Source<T>", "class Source<std::vector_element T>")
                         .replace("void mix<T>", "void mix<std::vector_element T>"),
                         functions[1].replace("struct Cell<T>", FILLED[1] + "struct Cell<T>"))
            made = ("int number = 1;\n  mut Cell<Held<_>> to = Cell<Held<_>>(Held<_>(Num<_>(number)));\n"
                    "  mut Source<Held<_>> from = Source<Held<_>>(Held<_>(Num<_>(number)));\n  mix(to, from);",
                    "let number = 1;\n  let held = Held { number: Num { value: &number } };\n"
                    "  let mut to = Cell { item: held };\n  let mut from = Source { own: 1, held };\n  mix(&mut to, &from);")
            pair = scene("generic_getter", name + suffix, functions, made,
                         ("int n = to.peek().number.value;", "let n = *to.peek().number.value;"),
                         ("from.add();", "from.add();"), ("std.meta", "std.vector"))
            routes += pair if own else (pair[0], replace(pair[1], never=False, twin=""))
    return tuple(routes)


VARIANCE = Group(
    "What a container holds may get a shorter lifetime as in Rust: by value, behind a read-only "
    "reference and in a class, never behind a `mut` reference, in `std::ref_cell` or in "
    "`std::mutex` (LC-4). `std::ref_cell` is `RefCell`, `std::mutex` `Mutex`. A callable is a "
    "function pointer, because `dyn Fn` allows no change of its signature at all. Its "
    "parameters go the opposite way and its result the same way. `std::task` is a future of a "
    "known type and a raw pointer `*mut` or `*const`. Every kind of type is returned with an "
    "unrelated lifetime, which is accepted only if the checker has no slot for it.", (
        Shape("container_variance", tuple(route for name in OWNING for route in shortened(name))),
        Shape("callable_variance", signatures()), Shape("callable_conversion", conversions()), Shape("type_slot", slots()),
        Shape("written_in_body", written_in_body()),
        Shape("results_only", results_only()),
        Shape("from_receiver", from_receiver()), Shape("two_steps", two_steps()),
        Shape("owed_relation", owed_relation()),
        Shape("generic_getter", generic_getter(),
              approximate="a branch on the kind of a type is a trait in Rust"),
        Shape("global_alias", global_alias(), approximate="a GTI global is a local in Rust"),
        Shape("from_temporary", tuple(route for name, (gti, rust) in FROM_TEMPORARY.items() for route in scene(
            "from_temporary", name, LOOKS, (
                f"mut int own = 1;\n  int more = 2;\n  int& kept = {gti};",
                f"let mut own = 1;\n  let more = 2;\n  let kept = {rust};"),
            READ, ("own = 4;", "own = 4;"), ()))),
        Shape("from_holder", from_holder()), Shape("callable_owns_list", owned_list("text") + owned_list("reference")),
        Shape("disjoint_cursor", disjoint_cursor()),
        Shape("payload_position", payload_position()),
        Shape("library_view", tuple(library_view(name, wrong) for name in VIEWS for wrong in (False, True)),
              approximate="a library view is a struct with a reference")))


# Decided differences ----------------------------------------------------------------------

OWN_NAME = "a class's own name"
LATE = "a receiver borrowed after the arguments"
# Pairs that both languages refuse at different places. A function stores a borrow where only a
# `static` one is right, and its parameter leaves the lifetime unwritten. LC-7 infers that the input
# must be `static` and blames the caller. Rust never infers and blames the function.
CALLER_BLAMED = ("*/callable_owns_list.*_returned_longer/*", "*/callable_owns_list.*_returned_ended/*")


def own_name(name: str, method: tuple[str, str], store: tuple[str, str], direct: str = "",
             read=("read(d.item)", "read(&d.item)"), **options) -> Route:
    """A method returns an object of its own class. Its receiver ends before the result."""
    def route(rust: str, **more) -> Route:
        return variant(name, T(
            "class Cursor<lifetime a> {\npublic:\n  mut $H(a) item;\n"
            f"  Cursor($H(a) item) : item(item) {{}}\n  {method[0]}\n}};",
            "#[derive(Clone, Copy)]\nstruct Cursor<'a> { item: $H(a) }\nimpl<'a> Cursor<'a> {\n"
            f"  {rust}\n}}"),
            T("mut Cursor<_> d{$M($V;_)};", "let mut d = Cursor { item: $M($V;_) };"),
            T("{\n    mut Cursor<_> first{$M($O;_)};\n    " + store[0] + "\n  }",
              "{\n    let mut first = Cursor { item: $M($O;_) };\n    " + store[1] + "\n  }"),
            Pair(*read), None, assigns=True, holders=COPYABLE, **more, **options)
    if not direct:
        return route(method[1])
    return route(method[1], difference=OWN_NAME,
                 direct=route(method[1].replace(direct, direct.replace("Self", "Cursor"))))


DECODER = ("class Seen<lifetime a> { public: int&<a> n; Seen(int&<a> n) : n(n) {} };\n"
           "struct Decoder {\n  mut int n = 1;\n  Decoder() = default;\n"
           "  int step() mut { this.n = this.n + 1; return this.n; }\n"
           "  int& part() { return this.n; }\n"
           "  void decode(int x) mut { this.n = this.n + x; }\n"
           "  void keep(int& x) mut { this.n = 5; this.n = x; }\n"
           "  void read(Seen<_> x) mut { this.n = 5; this.n = x.n; }\n"
           "  void inside() mut { $1 }\n};\n"
           "int bump(mut Decoder& d) { return d.step(); }\n"
           "void feed(mut Decoder& d, int x) { d.decode(x); }\n"
           "struct Case {\n  mut Decoder inner{};\n  Case() = default;\n"
           "  void inside() mut { $2 }\n};\n",
           "struct Seen<'a> { n: &'a i32 }\nstruct Decoder { n: i32 }\nimpl Decoder {\n"
           "  fn step(&mut self) -> i32 { self.n += 1; self.n }\n  fn part(&self) -> &i32 { &self.n }\n"
           "  fn decode(&mut self, x: i32) { self.n += x; }\n"
           "  fn keep(&mut self, x: &i32) { self.n = 5; self.n = *x; }\n"
           "  fn read(&mut self, x: Seen) { self.n = 5; self.n = *x.n; }\n"
           "  fn inside(&mut self) { $1 }\n}\n"
           "fn bump(d: &mut Decoder) -> i32 { d.step() }\n"
           "fn feed(d: &mut Decoder, x: i32) { d.decode(x) }\n"
           "struct Case { inner: Decoder }\nimpl Case { fn inside(&mut self) { $2 } }\n")
LINK = ("class Link<lifetime a> {\npublic:\n  mut Decoder&<a> to;\n"
        "  Link(mut Decoder&<a> to) : to(to) {}\n};\n"
        "int turn<lifetime a>(mut std::vector<Link<a>>& links, mut Decoder&<a> other) {\n"
        "  links.clear();\n  links.push_back(Link<a>(other));\n  return 1;\n}",
        "struct Link<'a> { to: &'a mut Decoder }\n"
        "fn turn<'a>(links: &mut Vec<Link<'a>>, other: &'a mut Decoder) -> i32 {\n"
        "  links.clear();\n  links.push(Link { to: other });\n  1\n}")


def late(name: str, gti: str, rust: str, direct: str = "", make=("", ""), inside: int = 0,
         never: bool = False, extra=("", ""), imports=(), twin: str = "late_receiver.local") -> Route:
    """`gti` is a call whose argument uses its receiver. `rust` says in which order."""
    def route(text: str, **more) -> Route:
        bodies = [["", ""], ["", ""]]
        if inside:
            bodies[0][inside - 1], bodies[1][inside - 1] = gti, text
        functions = [part.replace("$1", body[0]).replace("$2", body[1]) + more_text
                     for part, body, more_text in zip(DECODER, bodies, extra)]
        here = (gti, text) if not inside else (
            ("d.inside();", "d.inside();") if inside == 1 else ("c.inside();", "c.inside();"))
        return variant(name, T(*functions), NONE, T(
            f"mut Decoder d{{}};\n  mut Decoder e{{}};\n  mut Case c{{}};\n  {make[0]}{here[0]}",
            "let mut d = Decoder { n: 1 };\n  let mut e = Decoder { n: 1 };\n"
            f"  let mut c = Case {{ inner: Decoder {{ n: 1 }} }};\n  {make[1]}{here[1]}"),
            Pair("1", "1"), None, repeatable=False, inner=True, never=never, owners=("int",),
            holders=ONE, twin=twin if never else "", imports=imports, **more)
    if not direct:
        return route(rust)
    return route(rust, difference=LATE, direct=route(direct))


# Read-only methods of another class: the argument changes the object first.
METER = ("class Grip<lifetime a> {\npublic:\n  mut int&<a> n;\n  Grip(mut int&<a> n) : n(n) {}\n};\n"
         "class Meter {\npublic:\n  mut int n = 1;\n  Meter() = default;\n"
         "  int bump(int x) mut { this.n += x; return this.n; }\n  mut int& slot() mut { return this.n; }\n"
         "  int show(int x) { return this.n + x; }\n  int& at(int x) { return this.n; }\n"
         "  int look(int& x) { return this.n + x; }\n  int hold(Grip<_> x) { return this.n + x.n; }\n"
         "  int operator+(int x) { return this.n + x; }\n  int inside() mut { return $1; }\n};\n"
         "struct Panel {\n  mut Meter meter{};\n  Panel() = default;\n  int inside() mut { return $2; }\n};\n"
         "int raise(mut Meter& a) { return a.bump(3); }\nint eat(Meter a) { return a.n; }",
         "struct Grip<'a> { n: &'a mut i32 }\nstruct Meter { n: i32 }\nimpl Meter {\n"
         "  fn bump(&mut self, x: i32) -> i32 { self.n += x; self.n }\n"
         "  fn slot(&mut self) -> &mut i32 { &mut self.n }\n  fn show(&self, x: i32) -> i32 { self.n + x }\n"
         "  fn at(&self, _x: i32) -> &i32 { &self.n }\n  fn look(&self, x: &i32) -> i32 { self.n + *x }\n"
         "  fn hold(&self, x: Grip) -> i32 { self.n + *x.n }\n  fn plus(&self, x: i32) -> i32 { self.n + x }\n"
         "  fn inside(&mut self) -> i32 { $1 }\n}\nstruct Panel { meter: Meter }\n"
         "impl Panel { fn inside(&mut self) -> i32 { $2 } }\n"
         "fn raise(a: &mut Meter) -> i32 { a.bump(3) }\nfn eat(a: Meter) -> i32 { a.n }")
METERS = ("mut Meter a{};\n  mut Panel panel{};",
          "let mut a = Meter { n: 1 };\n  let mut panel = Panel { meter: Meter { n: 1 } };")


def reader(name: str, gti: str, first: str, call: str, make=("", ""), inside: int = 0,
           direct: str = "", never: bool = False) -> Route:
    """A read-only method. `first` is the argument, and `call` the call with `x` for it."""
    def route(text: str, **more) -> Route:
        bodies = [["0", "0"], ["0", "0"]]
        if inside:
            bodies[0][inside - 1], bodies[1][inside - 1] = gti, text
        functions = [part.replace("$1", body[0]).replace("$2", body[1]) for part, body in zip(METER, bodies)]
        here = (gti, text) if not inside else (("a.inside()",) * 2 if inside == 1 else ("panel.inside()",) * 2)
        return variant(name, T(*functions), NONE, T(
            f"{METERS[0]}\n  {make[0]}int n = {here[0]};", f"{METERS[1]}\n  {make[1]}let n = {here[1]};"),
            Pair("n", "n"), None, repeatable=False, inner=True, never=never, owners=("int",), holders=ONE,
            imports=("std.utility",), twin="late_reader.local" if never else "", **more)
    in_turn = f"{{ let x = {first}; {call} }}"
    return route(in_turn) if never else route(in_turn, difference=LATE, direct=route(direct or call.replace("x", first)))


LATE_READERS = (
    reader("local", "a.show(a.bump(3))", "a.bump(3)", "a.show(x)"),
    reader("local_passed", "a.show(raise(a))", "raise(&mut a)", "a.show(x)"),
    reader("nested", "a.show(a.show(a.bump(3)))", "{ let y = a.bump(3); a.show(y) }", "a.show(x)",
           direct="a.show(a.show(a.bump(3)))"),
    reader("this", "this.show(this.bump(3))", "self.bump(3)", "self.show(x)", inside=1),
    reader("field", "panel.meter.show(panel.meter.bump(3))", "panel.meter.bump(3)", "panel.meter.show(x)"),
    reader("field_of_this", "this.meter.show(this.meter.bump(3))", "self.meter.bump(3)", "self.meter.show(x)", inside=2),
    reader("reference", "r.show(r.bump(3))", "r.bump(3)", "r.show(x)",
           make=("mut Meter& r = a;\n  ", "let r = &mut a;\n  ")),
    reader("operator", "a + a.bump(3)", "a.bump(3)", "a.plus(x)"),
    reader("result_kept", "a.at(a.bump(3))", "a.bump(3)", "*a.at(x)"),
    # Wrong: the argument still holds a `mut` borrow of the receiver.
    reader("argument_borrows", "a.look(a.slot())", "a.slot()", "a.look(x)", never=True),
    reader("argument_holds", "a.hold(Grip<_>(a.slot()))", "Grip { n: a.slot() }", "a.hold(x)", never=True),
    # Wrong: the borrow is there before the call.
    reader("earlier_reference", "r.show(a.bump(3))", "a.bump(3)", "r.show(x)",
           make=("Meter& r = a;\n  ", "let r = &a;\n  "), never=True),
    reader("moved_under_reference", "r.show(eat(std::move(a)))", "eat(a)", "r.show(x)",
           make=("Meter& r = a;\n  ", "let r = &a;\n  "), never=True))


def owner_changed(name: str, kinds: tuple[str, str], make: tuple[str, str], call: tuple[str, str],
                  change: tuple[str, str] = ("", ""), extra: tuple[str, str] = ("", "")) -> Route:
    """The receiver is a place inside an owner, and the argument can destroy that place.

    Computing the place first is a use after free, but with the argument in a local first rustc
    accepts the Rust text. So the Rust text has the same words as GTI. `change` is what the
    function `change` does to the owner.
    """
    functions = (f"int change(mut {kinds[0]}& all) {{ {change[0]} return 1; }}",
                 f"fn change(all: &mut {kinds[1]}) -> i32 {{ {change[1]} 1 }}")
    return late(f"owner_{name}", call[0], call[1], never=True,
                imports=tuple(f"std.{module}" for kind, module in
                              (("unique_ptr", "memory"), ("optional", "optional"), ("map", "map"))
                              if f"std::{kind}<" in kinds[0]),
                make=(f"mut {kinds[0]} all{make[0]};\n  ", f"let mut all = {make[1]};\n  "),
                extra=extra if extra[0] else functions)


LIST_TYPE = ("std::vector<Decoder>", "Vec<Decoder>")
ONE_DECODER = ("{};\n  all.push_back(Decoder())", "vec![Decoder { n: 1 }]")
GROWN = ("for (mut int i = 0; i < 1000; ++i) { all.push_back(Decoder()); }",
         "for _ in 0..1000 { all.push(Decoder { n: 1 }); }")
OWNER = ("struct Owner {\n  mut std::vector<Decoder> items{};\n  Owner() = default;\n"
         "  mut Decoder& first() mut { return this.items[0u64]; }\n"
         f"  int grow() mut {{ {GROWN[0].replace('all.', 'this.items.')} return 1; }}\n}};",
         "struct Owner { items: Vec<Decoder> }\nimpl Owner {\n"
         "  fn first(&mut self) -> &mut Decoder { &mut self.items[0] }\n"
         f"  fn grow(&mut self) -> i32 {{ {GROWN[1].replace('all.', 'self.items.')} 1 }}\n}}")


def in_order(receiver: str, argument: str = "") -> tuple[str, str]:
    """The argument in a local first, and the same words as in GTI."""
    argument = argument or f"{receiver}.step()"
    return (f"let x = {argument}; {receiver}.decode(x);", f"{receiver}.decode({argument});")


DIFFERENCES = Group(
    "These rules are decided and are not Rust's, so the Rust text says what the rule means. "
    "rustc judges the same words as well, and the programs that it refuses are counted as a "
    "decided difference. The enclosing class's own name without lifetimes, in the result of a "
    "method, is the class with this object's lifetimes, so Rust has `Self`; with the bare name "
    "the result would borrow the receiver. A call borrows a plain receiver after its arguments, "
    "so Rust puts the argument in a local first.", (
        Shape("own_name", (
            own_name("result", ("Cursor next() { return Cursor(this.item); }",
                                "fn next(&self) -> Self { Cursor { item: self.item } }"),
                     ("d = first.next();", "d = first.next();"), direct="-> Self"),
            own_name("result_mut", ("Cursor next() mut { return Cursor(this.item); }",
                                    "fn next(&mut self) -> Self { Cursor { item: self.item } }"),
                     ("d = first.next();", "d = first.next();"), direct="-> Self"),
            own_name("result_in_list", (
                "std::vector<Cursor> all() {\n    mut std::vector<Cursor<a>> out{};\n"
                "    out.push_back(Cursor<a>(this.item));\n    return out;\n  }",
                "fn all(&self) -> Vec<Self> { vec![Cursor { item: self.item }] }"),
                ("mut auto all = first.all(); d = all[0u64];", "let all = first.all(); d = all[0];"),
                direct="Vec<Self>"),
            # The name of another class is an unwritten borrow, which is of the receiver.
            own_name("other_class", ("$H(e) peek() { return this.item; }",
                                     "fn peek(&self) -> $H(_) { self.item }"),
                     ("d.item = first.peek();", "d.item = first.peek();"), never=True, inner=True,
                     twin="own_name.result"),
            # In a parameter the name is a class with lifetimes of its own.
            own_name("parameter", ("Cursor pass(Cursor other) { return Cursor(other.item); }",
                                   "fn pass(&self, other: Cursor<'_>) -> Self { Cursor { item: other.item } }"),
                     ("d = d.pass(first);", "d = d.pass(first);"), never=True, unrelated=True,
                     twin="own_name.parameter_written"),
            own_name("parameter_written", (
                "Cursor pass(Cursor<a> other) { return Cursor(other.item); }",
                "fn pass(&self, other: Self) -> Self { Cursor { item: other.item } }"),
                ("d = d.pass(first);", "d = d.pass(first);"), "-> Self"))),
        Shape("late_reader", LATE_READERS),
        Shape("late_receiver", (
            late("local", "d.decode(d.step());", *in_order("d")),
            late("local_passed", "d.decode(bump(d));", "let x = bump(&mut d); d.decode(x);",
                 "d.decode(bump(&mut d));"),
            late("this", "this.decode(this.step());", *in_order("self"), inside=1),
            late("reference", "r.decode(r.step());", *in_order("r"),
                 make=("mut Decoder& r = d;\n  ", "let r = &mut d;\n  ")),
            late("field", "c.inner.decode(c.inner.step());", *in_order("c.inner")),
            late("field_of_this", "this.inner.decode(this.inner.step());", *in_order("self.inner"),
                 inside=2),
            # Wrong: the argument still holds a borrow of the receiver.
            late("argument_borrows", "d.keep(d.part());", "let x = d.part(); d.keep(x);", never=True),
            late("argument_holds", "d.read(Seen<_>(d.part()));",
                 "let x = Seen { n: d.part() }; d.read(x);", never=True),
            # The borrow is there before the call.
            late("earlier_reference", "r.decode(d.step());", "let x = d.step(); r.decode(x);",
                 make=("mut Decoder& r = d;\n  ", "let r = &mut d;\n  "), never=True),
            # The receiver is reached through a reference that the argument replaces.
            late("argument_replaces", "links[0u64].to.decode(turn(links, e));",
                 "let r = &mut *links[0].to; let x = turn(&mut links, &mut e); r.decode(x);",
                 make=("mut std::vector<Link<_>> links{};\n  links.push_back(Link<_>(d));\n  ",
                       "let mut links = vec![Link { to: &mut d }];\n  "), never=True, extra=LINK),
            # The receiver is inside an owner, which the argument grows, empties or replaces.
            owner_changed("grown", LIST_TYPE, ONE_DECODER,
                          ("all[0u64].decode(change(all));", "all[0].decode(change(&mut all));"), GROWN),
            owner_changed("cleared", LIST_TYPE, ONE_DECODER,
                          ("all[0u64].decode(change(all));", "all[0].decode(change(&mut all));"),
                          ("all.clear(); all.shrink_to_fit();", "all.clear(); all.shrink_to_fit();")),
            owner_changed("front_grown", LIST_TYPE, ONE_DECODER,
                          ("all.front().decode(change(all));",
                           "all.first_mut().unwrap().decode(change(&mut all));"), GROWN),
            # This one is harmless when it runs, but a checker can't tell it from the others.
            owner_changed("element_used", LIST_TYPE, ONE_DECODER,
                          ("all[0u64].decode(all[0u64].step());", "all[0].decode(all[0].step());")),
            owner_changed("unique_replaced", ("std::unique_ptr<Decoder>", "Box<Decoder>"),
                          (" = std::make_unique<Decoder>()", "Box::new(Decoder { n: 1 })"),
                          ("all->decode(change(all));", "all.decode(change(&mut all));"),
                          ("all = std::make_unique<Decoder>();", "*all = Box::new(Decoder { n: 1 });")),
            owner_changed("optional_emptied", ("std::optional<Decoder>", "Option<Decoder>"),
                          (" = std::optional<Decoder>(Decoder())", "Some(Decoder { n: 1 })"),
                          ("all.value().decode(change(all));",
                           "all.as_mut().unwrap().decode(change(&mut all));"),
                          ("all = std::optional<Decoder>();", "*all = None;")),
            owner_changed("entry_erased", ("std::map<int, Decoder>",
                                           "std::collections::BTreeMap<i32, Decoder>"),
                          ("{};\n  all.insert(1, Decoder())",
                           "std::collections::BTreeMap::from([(1, Decoder { n: 1 })])"),
                          ("all.at(1).decode(change(all));",
                           "all.get_mut(&1).unwrap().decode(change(&mut all));"),
                          ("all.erase(1);", "all.remove(&1);")),
            owner_changed("method_result", ("Owner", "Owner"),
                          ("{};\n  all.items.push_back(Decoder())",
                           "Owner { items: vec![Decoder { n: 1 }] }"),
                          ("all.first().decode(all.grow());", "all.first().decode(all.grow());"),
                          extra=OWNER),
            # Only the receiver of a method is borrowed late.
            late("first_parameter", "feed(d, d.step());",
                 "let r = &mut d; let x = d.step(); feed(r, x);", never=True))),
    ))

# Declared operators ----------------------------------------------------------------

# Every operator that a class may declare is a call, and the call borrows what the operands name.
# Rust gets plain methods: the borrows of `x.set(&y)` and of an overloaded `x += y` are the same.
CHANGING = {"add_assign": "+=", "subtract_assign": "-=", "multiply_assign": "*=", "divide_assign": "/=",
            "remainder_assign": "%=", "and_assign": "&=", "or_assign": "|=", "xor_assign": "^=",
            "left_assign": "<<=", "right_assign": ">>=", "assign": "=", "index": "[]", "call": "()"}
READING_OPERATORS = {"add": "+", "subtract": "-", "multiply": "*", "divide": "/", "remainder": "%", "and": "&", "or": "|",
           "xor": "^", "left": "<<", "right": ">>", "equal": "==", "not_equal": "!=", "less": "<",
           "less_equal": "<=", "greater": ">", "greater_equal": ">=", "read_index": "[]", "read_call": "()"}
COMPARES = ("==", "!=", "<", "<=", ">", ">=")
# The operator without an argument: its declaration in GTI, whether it changes the object, and its use.
OPERATORS_ALONE = {"dereference": ("int operator*() { return this.n; }", False, "int m = *$;"),
         "increment": ("void operator++() mut { this.n = 1; }", True, "++$;"),
         "decrement": ("void operator--() mut { this.n = 1; }", True, "--$;"),
         "complement": ("int operator~() { return this.n; }", False, "int m = ~$;"),
         "plus": ("int operator+() { return this.n; }", False, "int m = +$;"),
         "negate": ("int operator-() { return this.n; }", False, "int m = -$;"),
         "truth": ("operator bool() { return this.n == 1; }", False, "mut int m = 1;\n  if ($) { m = 2; }"),
         "convert": ("operator int64_t() { return 1; }", False, "int64_t m = int64_t($);")}
# These stand for the others of their kind, so only they are used on every receiver.
ON_EVERY_RECEIVER = ("add_assign", "assign", "index", "call", "add", "equal", "read_index", "read_call",
                     "dereference", "increment")
# Declarations, the receiver, another object, and what reads a number of the receiver.
RECEIVERS = {
    "local": ("mut $T x{$1};", "let mut x = $T::new($1);", "x", "y"),
    "field": ("mut Two w{$1};", "let mut w = Two { a: $T::new($1), b: $T::new($1) };", "w.a", "w.b"),
    "element": ("mut std::vector<$T> all{};\n  all.push_back($T($1));", "let mut all = vec![$T::new($1)];",
                ("all[0u64]", "all[0]"), "y"),
    "reference": ("mut $T x{$1};\n  mut $T& r = x;", "let mut x = $T::new($1);\n  let r = &mut x;", "r", "y")}


def operator_use(sign: str, receiver: str, argument: str) -> str:
    if sign in ("[]", "()"):
        return f"{receiver}{sign[0]}{argument}{sign[1]}"
    return f"{receiver} {sign} {argument}"


def declared(name: str, functions: tuple[str, str], made: tuple[str, str], steps: tuple[str, str], never: bool,
             twin: str = "", shape: str = "declared_operator") -> Route:
    return variant(name, T(*functions), NONE, T(*("\n  ".join(pair) for pair in zip(made, steps))), Pair("n", "n"), None,
                   repeatable=False, inner=True, never=never, owners=("int",), holders=ONE,
                   imports=("std.utility", "std.vector"), twin=f"{shape}.{twin}" if never else "")


def number(gti: str, rust: str) -> tuple[str, str]:
    """A class with one declared operator, and an object with two of them."""
    return (f"class Num {{\npublic:\n  mut int n;\n  Num(int n) : n(n) {{}}\n  int& look() {{ return this.n; }}\n"
            f"  mut int& slot() mut {{ return this.n; }}\n  {gti}\n}};\n"
            "class Two {\npublic:\n  mut Num a;\n  mut Num b;\n  Two(int n) : a(Num(n)), b(Num(n)) {}\n};",
            "struct Num { n: i32 }\nimpl Num {\n  fn new(n: i32) -> Self { Num { n } }\n"
            "  fn look(&self) -> &i32 { &self.n }\n  fn slot(&mut self) -> &mut i32 { &mut self.n }\n"
            f"  {rust}\n}}\nstruct Two {{ a: Num, b: Num }}")


def receiver_of(name: str, kind: str, argument: str) -> tuple[tuple[str, str], tuple[str, str], tuple[str, str]]:
    """The declarations, the receiver and the other object, each in GTI and in Rust."""
    gti, rust, place, other = RECEIVERS[name]
    made = [text.replace("$T", kind).replace("$1", argument) for text in (gti, rust)]
    if other == "y":
        made = [f"{made[0]}\n  mut {kind} y{{{argument}}};", f"{made[1]}\n  let mut y = {kind}::new({argument});"]
    return tuple(made), place if isinstance(place, tuple) else (place, place), (other, other)


def on_number(name: str, sign: str, receiver: str, changes: bool) -> list[Route]:
    """An operator with an argument by reference."""
    compares, silent = sign in COMPARES, sign.endswith("=") and sign not in COMPARES
    gives, access = ("bool", "bool") if compares else ("void", "") if silent else ("int", "i32"), " mut" if changes else ""

    def functions(of: str = "Num", mutable: str = "") -> tuple[str, str]:
        value = "o.n" if of == "Num" else "o"
        body = [f"this.n = {value};"] if changes else []
        body += [] if silent else [f"return this.n {sign} {value};" if compares else f"return {value};"]
        rust = "*o" if of == "int" else "o.n"
        text = [f"self.n = {rust};"] if changes else []
        text += [] if silent else [f"self.n {sign} {rust}" if compares else rust]
        return number(f"{gives[0]} operator{sign}({mutable}{of}& o){access} {{ {' '.join(body)} }}",
                      f"fn act(&{'mut ' if changes else ''}self, o: &{mutable}{'i32' if of == 'int' else of})"
                      + (f" -> {gives[1]}" if gives[1] else "") + f" {{ {' '.join(text)} }}")
    made, place, other = receiver_of(receiver, "Num", "1")

    def act(argument: tuple[str, str], mutable: str = "") -> tuple[str, str]:
        gti, rust = operator_use(sign, place[0], argument[0]), f"{place[1]}.act(&{mutable}{argument[1]})"
        return ((f"{gti};", f"{rust};") if silent else
                (f"int m = {gti} ? 1 : 2;" if compares else f"int m = {gti};", f"let m = {rust};"))
    after = f"int n = {place[0]}.n;", f"let n = {place[1]}.n;"
    look = f"int& view = {place[0]}.look();", f"let view = {place[1]}.look();"
    slot = f"mut int& hold = {place[0]}.slot();", f"let hold = {place[1]}.slot();"
    base = f"{name}_{receiver}"

    def route(case: str, never: bool, *steps: tuple[str, str], of: str = "Num", mutable: str = "", twin: str = "other") -> Route:
        return declared(f"{base}_{case}", functions(of, mutable), made, tuple("\n  ".join(side) for side in zip(*steps)),
                        never, f"{base}_{twin}")
    routes = [route("other", False, act(other), after),
              # Only an operator that changes its receiver makes this wrong.
              route("self", changes, act(place), after)]
    if name not in ON_EVERY_RECEIVER and changes:  # `self` is the wrong one
        return routes
    if changes:
        part = tuple(f"{text}.n" for text in place)
        routes += [route("part", True, act(part), after, of="int"),
                   route("while_seen", True, look, act(other), ("int n = view;", "let n = *view;")),
                   route("after_seen", False, look, ("int k = view;", "let k = *view;"), act(other), after)]
    else:
        routes += [route("while_held", True, slot, act(other), ("hold = 1;", "*hold = 1;"), after),
                   route("after_held", False, slot, ("hold = 1;", "*hold = 1;"), act(other), after)]
    if name == "add_assign":
        kept = f"int& view = {other[0]}.look();", f"let view = {other[1]}.look();"
        routes += [route("mut_self", True, act((place[0], "*r" if receiver == "reference" else place[1]), "mut "), after, mutable="mut ", twin="mut_other"),
                   route("mut_other", False, act(other, "mut "), after, mutable="mut "),
                   route("mut_other_seen", True, kept, act(other, "mut "), ("int n = view;", "let n = *view;"),
                         mutable="mut ", twin="mut_other")]
    return routes


def without_argument(name: str, receiver: str) -> list[Route]:
    gti, changes, use = OPERATORS_ALONE[name]
    made, place, _ = receiver_of(receiver, "Num", "1")
    functions = number(gti, "fn act(&mut self) { self.n = 1; }" if changes else "fn act(&self) -> i32 { self.n }")
    act = use.replace("$", place[0]), f"{place[1]}.act();"
    after = f"int n = {place[0]}.n;", f"let n = {place[1]}.n;"
    borrow, end = (((f"int& view = {place[0]}.look();", f"let view = {place[1]}.look();"), ("int k = view;", "let k = *view;"))
                   if changes else ((f"mut int& hold = {place[0]}.slot();", f"let hold = {place[1]}.slot();"),
                                    ("hold = 1;", "*hold = 1;")))
    return [declared(f"{name}_{receiver}_{case}", functions, made, tuple("\n  ".join(side) for side in zip(*steps)), wrong,
                     f"{name}_{receiver}_after") for case, wrong, steps in (
        ("after", False, (borrow, end, act, after)), ("while", True, (borrow, act, end, after)))]


def keeps_argument(name: str, sign: str, receiver: str) -> list[Route]:
    """The operator keeps a borrow of its argument in the receiver."""
    # `[]` has to return something, and an assignment takes a whole object (#1499).
    kind, value = ("Look<a>", "x") if sign == "=" else ("int&<a>", "Look<a>(x)")
    returns = ("int", " return 1;") if sign == "[]" else ("void", "")

    functions = (
        "struct Look<lifetime a> {\n  int&<a> at;\n  Look(int&<a> at) : at(at) {}\n};\n"
        "class Keep<lifetime a> {\npublic:\n  mut Look<a> seen;\n  mut int own = 1;\n  Keep(int&<a> x) : seen(Look<a>(x)) {}\n"
        f"  {returns[0]} operator{sign}({kind} x) mut {{ this.seen = {value};{returns[1]} }}\n}};\n"
        "class Two<lifetime a> {\npublic:\n  mut Keep<a> a1;\n  mut Keep<a> b1;\n  Two(int&<a> x) : a1(Keep<a>(x)), b1(Keep<a>(x)) {}\n};",
        "#[derive(Clone, Copy)]\nstruct Look<'a> { at: &'a i32 }\nstruct Keep<'a> { seen: Look<'a>, own: i32 }\nimpl<'a> Keep<'a> {\n"
        "  fn new(x: &'a i32) -> Self { Keep { seen: Look { at: x }, own: 1 } }\n"
        "  fn act(&mut self, x: &'a i32) { self.seen = Look { at: x }; }\n}\n"
        "struct Two<'a> { a1: Keep<'a>, b1: Keep<'a> }")
    gti, rust, place, _ = RECEIVERS[receiver]
    place = place if isinstance(place, tuple) else (place.replace(".a", ".a1"),) * 2
    # Rust gets a borrow of `one` where GTI borrows the argument itself.
    made = ("mut int one = 1;\n  mut int v = 1;\n  " + gti.replace("$T($1)", "Keep<_>(one)").replace("$T", "Keep<_>").replace("Two ", "Two<_> ").replace("$1", "one"),
            "let one = 1;\n  let mut v = 1;\n  " + rust.replace("Two { a:", "Two { a1:").replace(", b:", ", b1:").replace("$T", "Keep").replace("$1", "&one"))

    def act(argument: tuple[str, str]) -> tuple[str, str]:
        gti = operator_use(sign, place[0], f"Look<_>({argument[0]})" if sign == "=" else argument[0])
        return f"int m = {gti};" if sign == "[]" else f"{gti};", f"{place[1]}.act(&{argument[1]});"
    read = f"int n = {place[0]}.seen.at;", f"let n = *{place[1]}.seen.at;"
    own = act(tuple(f"{text}.own" for text in place))
    change = "v = 2;", "v = 2;"
    base = f"keeps_{name}_{receiver}"
    ends = tuple(f"{{ {text} }}" for text in map(" ".join, zip(("int brief = 1;", "let brief = 1;"), act(("brief", "brief")))))
    return [declared(f"{base}_{case}", functions, made, tuple("\n  ".join(side) for side in zip(*steps)), wrong,
                     f"{base}_read_first") for case, wrong, steps in (
        ("read_first", False, (act(("v", "v")), read, change)), ("changed", True, (act(("v", "v")), change, read)),
        ("ended", True, (ends, read)), ("own_part", True, (own, read)))]


def declared_operators() -> tuple[Route, ...]:
    routes: list[Route] = []
    for signs, changes in ((CHANGING, True), (READING_OPERATORS, False)):
        for name, sign in signs.items():
            for receiver in RECEIVERS if name in ON_EVERY_RECEIVER else ("local",):
                routes += on_number(name, sign, receiver, changes)
    for name in OPERATORS_ALONE:
        for receiver in RECEIVERS if name in ON_EVERY_RECEIVER else ("local",):
            routes += without_argument(name, receiver)
    for name in ("add_assign", "assign", "index", "call"):
        for receiver in RECEIVERS:
            routes += keeps_argument(name, CHANGING[name], receiver)
    return tuple(routes)


# Calls that a program writes without a call. Each entry has what the class declares, what stands
# beside it, and the use in GTI. Rust writes the plain call that it means.
READING_CALLS = {  # while a `mut` reference into `x` lives, and after it
    "constructor_of_declaration": ("", "struct Took { int m; implicit Took(Num& o) : m(o.n) {} };", "Took t = x;"),
    "conversion_of_declaration": ("implicit operator int64_t() { return 1; }", "", "int64_t t = x;"),
    "conversion_of_result": ("implicit operator int64_t() { return 1; }",
                             "int64_t given(Num& o) { return o; }", "int64_t t = given(x);"),
    "truth_not": ("operator bool() { return true; }", "", "bool t = !x;"),
    "truth_and": ("operator bool() { return true; }", "", "bool t = x && true;"),
    "truth_ternary": ("operator bool() { return true; }", "", "int t = x ? 1 : 2;"),
    "truth_while": ("operator bool() { return this.n == 5; }", "", "while (x) { break; }"),
    "truth_do": ("operator bool() { return this.n == 5; }", "", "do { } while (x);"),
    "truth_for": ("operator bool() { return this.n == 5; }", "", "for (mut int i = 0; x; ++i) { break; }"),
    "generic_add": ("int operator+(Num& o) { return o.n; }",
                    "int sum<T>(T& a, T& b) requires requires(T& u, T& v) { { u + v } -> int; } { return a + b; }",
                    "int t = sum(x, x);"),
    "generic_less": ("bool operator<(Num& o) { return this.n < o.n; }",
                     "bool less<T>(T& a, T& b) requires requires(T& u, T& v) { { u < v } -> bool; } { return a < b; }",
                     "bool t = less(x, x);"),
    "macro_of_field": ("", "#macro int same(int v) { return v; }", "int t = same!(x.n);"),
    "macro_of_field_twice": ("", "#macro int twice(int v) { return v + v; }", "int t = twice!(x.n);"),
    "macro_of_object": ("", "#macro int same(Num v) { Num s = v; return s.n; }", "int t = same!(x);"),
    "structured_binding": ("", "", "auto [t] = x;"),
    "enum_equal": ("bool operator==(Num& o) { return this.n == o.n; }", "enum Item { none, some(Num x) };",
                   "bool t = Item::some(x) == Item::some(x);")}
VIEWED = {  # `v` borrows from `x`, which changes before or after `v` is read
    "index": ("int& operator[](int i) { return this.n; }", "", "int& v = x[0];"),
    "call": ("int& operator()() { return this.n; }", "", "int& v = x();"),
    "dereference": ("int& operator*() { return this.n; }", "", "int& v = *x;"),
    "arrow": ("Num& operator->() { return this; }", "", "int& v = x->n;"),
    "default_argument": ("", "int&<a> part<lifetime a>(Num&<a> o, int k = 1) { return o.n; }", "int& v = part(x);"),
    "unsafe_function": ("", "unsafe int&<a> part<lifetime a>(Num&<a> o) { return o.n; }",
                        "int& v = got(x);", "int&<a> got<lifetime a>(Num&<a> o) { unsafe { return part(o); } }"),
    "function_value": ("", "int&<a> part<lifetime a>(Num&<a> o) { return o.n; }", "auto part_of = part;\n  int& v = part_of(x);"),
    "virtual_index": ("virtual int& operator[](int i) { return this.n; }",
                      "class Sub : public Num {\npublic:\n  Sub() : Num(1) {}\n  int& operator[](int i) override { return this.n; }\n};\n"
                      "int&<a> part<lifetime a>(Num&<a> o) { return o[0]; }", "int& v = part(x);")}
OWN = {  # the receiver, or what the call changes, is an operand too
    "default_argument": ("void put(Num& o, int k = 1) mut { this.n = o.n; }", "", "x.put($);"),
    "function_value": ("", "void both(mut Num& a, Num& b) { a.n = b.n; }", "auto go = both;\n  go(x, $);"),
    "arrow": ("void put(Num& o) mut { this.n = o.n; }\n  mut Num& operator->() mut { return this; }", "", "x->put($);"),
    "generic_compound": ("void operator+=(Num& o) mut { this.n = o.n; }",
                         "void grow<T>(mut T& a, T& b) requires requires(mut T& u, T& v) { { u += v }; } { a += b; }",
                         "grow(x, $);")}

# A function `run` with two steps, whose other order is wrong: `$1` and `$2`.
WITH_FUNCTION = (
    ("question_own", "class Num {\npublic:\n  mut int n;\n  Num(int n) : n(n) {}\n  mut int& slot() mut { return this.n; }\n};\n"
     "struct Bad { int n; Bad(int n) : n(n) {} };\nstruct Out { int n; Out(int n) : n(n) {} implicit Out(Bad b) : n(b.n) {} };\n"
     "for concept std::tryable<Num> {\n  using value_type = int;\n  using residual_type = Bad;\n"
     "  bool has_value(Num& o) { return true; }\n  int take_value(Num o) { return o.n; }\n"
     "  Bad take_residual(Num o) { return Bad(1); }\n};\n"
     "Out tried() {\n  mut Num x{1};\n  mut int& hold = x.slot();\n  $1\n  $2\n  return Out(1);\n}\nint run() { return tried().n; }",
     "struct Num { n: i32 }\nimpl Num { fn slot(&mut self) -> &mut i32 { &mut self.n } fn act(&self) -> i32 { self.n } }\n"
     "fn tried() -> i32 {\n  let mut x = Num { n: 1 };\n  let hold = x.slot();\n  $1\n  $2\n  1\n}\nfn run() -> i32 { tried() }",
     (("hold = 1;", "*hold = 1;"), ("int m = ?x;", "let m = x.act();"))),
    ("question_expected", "expected<int, int> tried() {\n  mut expected<int, int> x = 1;\n  mut int& hold = x.value();\n"
     "  $1\n  $2\n  return 1;\n}\nint run() { return tried().value(); }",
     "fn tried() -> Result<i32, i32> {\n  let mut x: Result<i32, i32> = Ok(1);\n  let hold = x.as_mut().unwrap();\n"
     "  $1\n  $2\n  Ok(1)\n}\nfn run() -> i32 { tried().unwrap() }",
     (("hold = 1;", "*hold = 1;"), ("int m = ?x;", "let m = x?;"))),
    ("range_own", "class Cursor<lifetime a> {\npublic:\n  int&<a> at;\n  mut int i = 0;\n  Cursor(int&<a> at) : at(at) {}\n"
     "  int&<a> operator*() { return this.at; }\n  void operator++() mut { this.i = this.i + 1; }\n"
     "  bool operator!=(Cursor<a>& o) { return this.i != 1; }\n};\nclass Bag {\npublic:\n  mut int n = 1;\n  Bag() = default;\n"
     "  Cursor<this> begin() { return Cursor<_>(this.n); }\n  Cursor<this> end() { return Cursor<_>(this.n); }\n};\n"
     "int run() {\n  mut Bag bag{};\n  mut int sum = 0;\n  for (int& v : bag) {\n    $1\n    $2\n    break;\n  }\n  return sum;\n}",
     "struct Cursor<'a> { at: &'a i32, i: i32 }\nimpl<'a> Iterator for Cursor<'a> {\n  type Item = &'a i32;\n"
     "  fn next(&mut self) -> Option<&'a i32> { if self.i == 1 { return None; } self.i += 1; Some(self.at) }\n}\n"
     "struct Bag { n: i32 }\nimpl Bag { fn begin(&self) -> Cursor<'_> { Cursor { at: &self.n, i: 0 } } }\n"
     "fn run() -> i32 {\n  let mut bag = Bag { n: 1 };\n  let mut sum = 0;\n  let mut it = bag.begin();\n"
     "  while let Some(v) = it.next() {\n    $1\n    $2\n    break;\n  }\n  sum\n}",
     (("sum = v;", "sum = *v;"), ("bag.n = 1;", "bag.n = 1;"))))


# The result borrows from `n`, whose text or number changes.
LENT_TEXT = ("import std.string;\nimport std.string_view;\n", "std::string_view<_> v = $;", ("int m = int(v.size());", "let m = v.len();"),
        ("n.s.push_back('c');", "n.s.push('c');"))
OWNS_TEXT = ("class Num {\npublic:\n  mut std::string s = std::string(\"a\");\n  Num() = default;\n  %s\n};",
             "struct Num { s: String }\nimpl Num {\n  fn new() -> Num { Num { s: String::from(\"a\") } }\n"
             "  fn act(&self) -> &str { &self.s }\n}\n%s")


def lending_forms() -> tuple[tuple, ...]:
    made = []

    def text(name: str, member: str, beside: str, use: str, rust_beside: str = "", rust_use: str = "n.act()",
             binds: str = "", rust_binds: str = "") -> None:
        gti, rust = OWNS_TEXT[0] % member, OWNS_TEXT[1] % rust_beside
        binds, rust_binds = binds or LENT_TEXT[1].replace("$", use), rust_binds or f"let v = {rust_use};"
        run = f"{LENT_TEXT[0]}{gti}\n{beside}\nint run() {{\n  mut Num n{{}};\n  {binds}\n  $1\n  $2\n  return 1;\n}}"
        made.append((name, run, f"{rust}\nfn run() -> i32 {{\n  let mut n = Num::new();\n  {rust_binds}\n  $1\n  $2\n  1\n}}",
                     (LENT_TEXT[2], LENT_TEXT[3])))
    for name, operator, use in (("binary", "+(int k)", "n + 1"), ("unary", "-()", "-n"), ("index", "[](int k)", "n[0]")):
        text(f"lends_text_{name}", f"std::string_view<this> operator{operator} {{ return this.s.view(); }}", "", use)
    text("lends_text_binding", "", "struct Two<lifetime a> { std::string_view<a> l; int r; "
         "Two(std::string_view<a> l, int r) : l(l), r(r) {} };", "", "struct Two<'a> { l: &'a str, r: i32 }",
         binds="auto [v, k] = Two<_>(n.s.view(), 1);", rust_binds="let Two { l: v, r: _k } = Two { l: n.act(), r: 1 };")
    made.append(("lends_text_question",
                 "import std.string;\nimport std.string_view;\n"
                 "expected<std::string_view<a>, int> find<lifetime a>(std::string&<a> x) { return x.view(); }\n"
                 "expected<int, int> tried() {\n  mut std::string n = std::string(\"a\");\n"
                 "  std::string_view<_> v = ?find(n);\n  $1\n  $2\n  return 1;\n}\nint run() { return tried().value(); }",
                 "fn find<'a>(x: &'a String) -> Result<&'a str, i32> { Ok(x) }\n"
                 "fn tried() -> Result<i32, i32> {\n  let mut n = String::from(\"a\");\n  let v = find(&n)?;\n"
                 "  $1\n  $2\n  Ok(1)\n}\nfn run() -> i32 { tried().unwrap() }",
                 (LENT_TEXT[2], ("n.push_back('c');", "n.push('c');"))))
    view = ("struct Lent<lifetime a> {\n  int&<a> value;\n  implicit Lent(int&<a> value) : value(value) {}\n};\n",
            "struct Lent<'a> { value: &'a i32 }\n")
    body = "  $1\n  $2\n"
    for name, gti, use, rust, rust_use in (
            ("function", "Lent<a> pass<lifetime a>(Lent<a> v) { return v; }", "pass(n)",
             "fn pass<'a>(v: Lent<'a>) -> Lent<'a> { v }", "pass(Lent { value: &n })"),
            ("method", "class Box {\npublic:\n  Box() = default;\n  Lent<a> pass<lifetime a>(Lent<a> v) { return v; }\n};",
             "Box().pass(n)", "struct Box0;\nimpl Box0 { fn pass<'a>(&self, v: Lent<'a>) -> Lent<'a> { v } }",
             "Box0.pass(Lent { value: &n })")):
        made.append((f"lends_converted_argument_{name}",
                     f"{view[0]}{gti}\nint run() {{\n  mut int n = 1;\n  Lent<_> v = {use};\n{body}  return 1;\n}}",
                     f"{view[1]}{rust}\nfn run() -> i32 {{\n  let mut n = 1;\n  let v = {rust_use};\n{body}  1\n}}",
                     (("int m = v.value;", "let m = *v.value;"), ("n = 2;", "n = 2;"))))
    made.append(("lends_reference_question",
                 "expected<int&<a>, int> find<lifetime a>(int&<a> x) { return x; }\n"
                 f"expected<int, int> tried() {{\n  mut int n = 1;\n  int& v = ?find(n);\n{body}  return 1;\n}}\n"
                 "int run() { return tried().value(); }",
                 "fn find<'a>(x: &'a i32) -> Result<&'a i32, i32> { Ok(x) }\n"
                 f"fn tried() -> Result<i32, i32> {{\n  let mut n = 1;\n  let v = find(&n)?;\n{body}  Ok(1)\n}}\n"
                 "fn run() -> i32 { tried().unwrap() }",
                 (("int m = v;", "let m = *v;"), ("n = 2;", "n = 2;"))))
    return tuple(made)

def call_forms() -> tuple[Route, ...]:
    routes = []

    def add(name: str, functions: tuple[str, str], other: bool, wrong: tuple, right: tuple) -> None:
        made = "mut Num x{1};", "let mut x = Num::new(1);"
        if other:
            made = f"{made[0]}\n  mut Num y{{1}};", f"{made[1]}\n  let mut y = Num::new(1);"
        for suffix, steps, never in (("right", right, False), ("wrong", wrong, True)):
            routes.append(declared(f"{name}_{suffix}", functions, made, tuple("\n  ".join(side) for side in zip(*steps)),
                                   never, f"{name}_right", "call_form"))

    def texts(member: str, beside: tuple[str, ...], rust: str) -> tuple[str, str]:
        gti, rust = number(member, rust)
        return "\n".join((gti, *filter(None, beside))), rust
    hold, end, after = ("mut int& hold = x.slot();", "let hold = x.slot();"), ("hold = 1;", "*hold = 1;"), ("int n = x.n;", "let n = x.n;")
    for name, (member, beside, use) in READING_CALLS.items():
        act = use, "x.act();"
        add(f"reads_{name}", texts(member, (beside,), "fn act(&self) -> i32 { self.n }"), False,
            (hold, act, end, after), (hold, end, act, after))
    view, change, read = "let v = x.act();", ("x.n = 1;", "x.n = 1;"), ("int n = v;", "let n = *v;")
    for name, (member, beside, use, *more) in VIEWED.items():
        add(f"viewed_{name}", texts(member, (beside, *more), "fn act(&self) -> &i32 { &self.n }"), False,
            ((use, view), change, read), ((use, view), read, change))
    for name, (member, beside, use) in OWN.items():
        functions = texts(member, (beside,), "fn act(&mut self, o: &Num) { self.n = o.n; }")
        wrong, right = (((use.replace("$", which), f"x.act(&{which});"), after) for which in ("x", "y"))
        add(f"own_{name}", functions, True, wrong, right)
    # A method that calls another one without `this.`
    for name, member, rust in (
            ("wrong", "void both() mut { put(this.n); }", "fn both(&mut self) { self.put(&self.n); }"),
            ("right", "void both() mut { int k = this.n; put(k); }", "fn both(&mut self) { let k = self.n; self.put(&k); }")):
        routes.append(declared(f"own_unwritten_receiver_{name}", number(
            f"void put(int& o) mut {{ this.n = o; }}\n  {member}", f"fn put(&mut self, o: &i32) {{ self.n = *o; }}\n  {rust}"),
            ("mut Num x{1};\n  x.both();", "let mut x = Num::new(1);\n  x.both();"), after, name == "wrong",
            "own_unwritten_receiver_right", "call_form"))
    for name, gti, rust, texts_of in WITH_FUNCTION + lending_forms():
        for suffix, (first, second) in (("right", texts_of), ("wrong", texts_of[::-1])):
            functions = tuple(text.replace("$1", a).replace("$2", b) for text, a, b in zip((gti, rust), first, second))
            routes.append(declared(f"{name}_{suffix}", functions,
                                   ("", ""), ("int n = run();", "let n = run();"), suffix == "wrong", f"{name}_right", "call_form"))
    return tuple(routes)


# A function gives out what the owner itself stores, with the lifetime of what the owner borrows.
# The source of each wrong route, in GTI and in Rust. The right twin gives out `own.link`.
OWN_SOURCES = {
    "field": ("own.count", "own.count"), "element": ("own.nums[0u64]", "own.nums[0]"),
    "unique": ("*own.box", "*own.boxed"), "nested": ("own.inside.count", "own.inside.count"),
    "base": ("own.low", "own.base.low")}
OWN_CLASSES = (
    "import std.memory;\nimport std.optional;\nimport std.string;\nimport std.string_view;\n"
    "struct Inside { mut int count = 3; Inside() = default; };\n"
    "class Lowest {\npublic:\n  mut int low = 3;\n  Lowest() = default;\n};\n"
    "class Owning<lifetime a> : public Lowest {\npublic:\n  int&<a> link;\n  mut int count = 3;\n  mut Inside inside{};\n"
    "  mut std::vector<int> nums{};\n  mut std::unique_ptr<int> box = std::make_unique<int>(3);\n"
    "  Owning(int&<a> link) : Lowest(), link(link) { this.nums.push_back(3); }\n};\n"
    "class Naming<lifetime a> {\npublic:\n  std::string_view<a> link;\n  mut std::string text = std::string(\"abc\");\n"
    "  Naming(std::string_view<a> link) : link(link) {}\n};\n",
    "struct Inside { count: i32 }\nstruct Lowest { low: i32 }\n"
    "struct Owning<'a> { link: &'a i32, count: i32, inside: Inside, nums: Vec<i32>, boxed: Box<i32>, base: Lowest }\n"
    "impl<'a> Owning<'a> {\n  fn new(link: &'a i32) -> Self {\n    Owning { link, count: 3, inside: Inside { count: 3 }, "
    "nums: vec![3], boxed: Box::new(3), base: Lowest { low: 3 } }\n  }\n}\n"
    "struct Naming<'a> { link: &'a str, text: String }\n"
    "impl<'a> Naming<'a> { fn new(link: &'a str) -> Self { Naming { link, text: String::from(\"abc\") } } }\n")
# The result type, its value, and how `main` reads it. `$` is the source.
OWN_CARRIERS = {
    "reference": ("", "int&<a>", "$", "r", "", "&'a i32", "&$", "*r"),
    "class": ("struct Holds<lifetime a> { int&<a> value; Holds(int&<a> value) : value(value) {} };\n",
              "Holds<a>", "Holds<_>($)", "r.value", "struct Holds<'a> { value: &'a i32 }\n",
              "Holds<'a>", "Holds { value: &$ }", "*r.value"),
    "enum": ("enum class Case<lifetime a> { none, some(int&<a> value) };\n"
             "int inner(Case& c) { switch (c) { case Case::none: return 0; case Case::some(auto& v): return v; } }\n",
             "Case<a>", "Case<_>::some($)", "inner(r)",
             "enum Case<'a> { None, Some(&'a i32) }\n"
             "fn inner(c: &Case) -> i32 { match c { Case::None => 0, Case::Some(v) => **v } }\n",
             "Case<'a>", "Case::Some(&$)", "inner(&r)"),
    "nested_enum": ("enum class Case<lifetime a> { none, some(int&<a> value) };\n"
                    "enum class Nest<lifetime a> { none, in(Case<a> value) };\n"
                    "int inner(Case& c) { switch (c) { case Case::none: return 0; case Case::some(auto& v): return v; } }\n"
                    "int deep(Nest& c) { switch (c) { case Nest::none: return 0; case Nest::in(auto& v): return inner(v); } }\n",
                    "Nest<a>", "Nest<_>::in(Case<_>::some($))", "deep(r)",
                    "enum Case<'a> { None, Some(&'a i32) }\nenum Nest<'a> { None, In(Case<'a>) }\n"
                    "fn inner(c: &Case) -> i32 { match c { Case::None => 0, Case::Some(v) => **v } }\n"
                    "fn deep(c: &Nest) -> i32 { match c { Nest::None => 0, Nest::In(v) => inner(v) } }\n",
                    "Nest<'a>", "Nest::In(Case::Some(&$))", "deep(&r)"),
    "pair": ("struct Holds<lifetime a> { int&<a> value; Holds(int&<a> value) : value(value) {} };\n",
             "std::pair<Holds<a>, int>", "std::make_pair(Holds<_>($), 1)", "r.first.value",
             "struct Holds<'a> { value: &'a i32 }\n", "(Holds<'a>, i32)", "(Holds { value: &$ }, 1)", "*r.0.value"),
    "text": ("", "std::string_view<a>", "$", "int(r.size())", "", "&'a str", "&$", "r.len() as i32"),
    "optional_text": ("", "std::optional<std::string_view<a>>", "std::optional<std::string_view<_>>($)",
                      "int(r.value().size())", "", "Option<&'a str>", "Some(&$)", "r.unwrap().len() as i32"),
    "expected_text": ("", "expected<std::string_view<a>, int>", "$", "int(r.value().size())",
                      "", "Result<&'a str, i32>", "Ok(&$)", "r.unwrap().len() as i32")}


# What writes to each source, in GTI and in Rust.
OWN_WRITES = {
    "field": ("own.count = 4;",) * 2, "element": ("own.nums[0u64] = 4;", "own.nums[0] = 4;"),
    "unique": ("own.box = std::make_unique<int>(4);", "own.boxed = Box::new(4);"),
    "nested": ("own.inside.count = 4;",) * 2, "base": ("own.low = 4;", "own.base.low = 4;")}


def own_storage_given() -> tuple[Route, ...]:
    routes = []

    def add(name: str, carrier: str, sources: dict, functions: tuple[str, str], use: tuple[str, str]) -> None:
        """`$` in the functions is the value with the source in it, `$t` the type."""
        gti, kind, value, _, rust, rust_kind, rust_value, _ = OWN_CARRIERS[carrier]
        text = "text" in carrier
        owner, start = ("Naming", ('"abc"', '"abc"')) if text else ("Owning", ("n", "&n"))
        for source, places in {**sources, "": ("own.link", "*own.link")}.items():
            made = [part.replace("$t", type_).replace("$o", owner).replace("$v", text_.replace("$", place))
                    for part, type_, text_, place in zip(functions, (kind, rust_kind), (value, rust_value), places)]
            suffix = f"wrong_{source}" if source else "right"
            routes.append(declared(
                f"{name}_{suffix}", (OWN_CLASSES[0] + gti + made[0], OWN_CLASSES[1] + rust + made[1]),
                (f"int n = 1;\n  {owner}<_> own{{{start[0]}}};", f"let n = 1;\n  let own = {owner}::new({start[1]});"),
                use, bool(source), f"{name}_right", "own_storage_given"))
    for carrier, (*_, read, _, _, _, rust_read) in OWN_CARRIERS.items():
        sources = {"field": ("own.text.view()", "own.text")} if "text" in carrier else OWN_SOURCES
        hold = "int& r" if carrier == "reference" else "auto r"
        reads = f"int m = {read};", f"let m = {rust_read};"
        add(f"returned_{carrier}", carrier, sources,
            ("$t make<lifetime a>($o<a>& own) { return $v; }", "fn make<'a>(own: &$o<'a>) -> $t { $v }"),
            (f"{hold} = make(own);\n  {reads[0]}", f"let r = make(&own);\n  {reads[1]}"))
        if carrier == "enum":
            add(f"method_{carrier}", carrier, sources,
                ("struct Kit { Kit() = default; $t make<lifetime a>($o<a>& own) { return $v; } };",
                 "struct Kit;\nimpl Kit { fn make<'a>(&self, own: &$o<'a>) -> $t { $v } }"),
                (f"Kit kit{{}};\n  auto r = kit.make(own);\n  {reads[0]}", f"let r = Kit.make(&own);\n  {reads[1]}"))
    for carrier in ("class", "pair", "text"):
        sources = {"field": ("own.text.view()", "own.text")} if carrier == "text" else OWN_SOURCES
        first = OWN_CARRIERS[carrier][2].replace("$", '"x"' if carrier == "text" else "n"), \
            OWN_CARRIERS[carrier][6].replace("&$", '"x"' if carrier == "text" else "&n")
        add(f"stored_{carrier}", carrier, sources,
            ("void make<lifetime a>(mut $t& keep, $o<a>& own) { keep = $v; }", "fn make<'a>(keep: &mut $t, own: &$o<'a>) { *keep = $v; }"),
            (f"mut {OWN_CARRIERS[carrier][1].replace('<a>', '<_>')} r = {first[0]};\n  make(r, own);\n  int m = {OWN_CARRIERS[carrier][3]};",
             f"let mut r = {first[1]};\n  make(&mut r, &own);\n  let m = {OWN_CARRIERS[carrier][7]};"))
    for carrier in ("class", "enum", "nested_enum"):
        kind, read, rust_read = (OWN_CARRIERS[carrier][i].replace("<a>", "<_>") for i in (1, 3, 7))
        add(f"pushed_{carrier}", carrier, OWN_SOURCES,
            ("void make<lifetime a>(mut std::vector<$t>& keep, $o<a>& own) { keep.push_back($v); }",
             "fn make<'a>(keep: &mut Vec<$t>, own: &$o<'a>) { keep.push($v); }"),
            (f"mut std::vector<{kind}> all{{}};\n  make(all, own);\n  auto& r = all[0u64];\n  int m = {read};",
             f"let mut all = Vec::new();\n  make(&mut all, &own);\n  let r = &all[0];\n  let m = {rust_read};"))
    # The caller may end the owner, as the signature promises too much. Behind a list or a
    # unique owner the result then points to freed memory.
    for carrier in ("reference", "enum"):
        kind, read, rust_kind, rust_read = (OWN_CARRIERS[carrier][i] for i in (1, 3, 5, 7))
        hold = "int& r" if carrier == "reference" else "auto r"
        reads = f"int m = {read};", f"let m = {rust_read};"
        begin = "mut Owning<_> own{n};", "let mut own = Owning::new(&n);"
        ends = {"moved": ("take(std::move(own));", "take(own);"), "written": ("$w", "$w"),
                "grown": ("for (mut int i = 0; i < 100; ++i) { own.nums.push_back(i); }", "for i in 0..100 { own.nums.push(i); }")}
        for source in ("element", "unique", ""):
            place, value = {**OWN_SOURCES, "": ("own.link", "*own.link")}[source], OWN_CARRIERS[carrier]
            functions = (f"{OWN_CLASSES[0]}{value[0]}{kind} make<lifetime a>(Owning<a>& own) {{ return {value[2].replace('$', place[0])}; }}\n"
                         "void take(Owning<_> own) {}\n",
                         f"{OWN_CLASSES[1]}{value[4]}fn make<'a>(own: &Owning<'a>) -> {rust_kind} {{ {value[6].replace('$', place[1])} }}\n"
                         "fn take(_own: Owning) {}\n")
            for event, step in ends.items():
                if event == "grown" and source == "unique":
                    continue
                step = tuple(part.replace("$w", write) for part, write in zip(step, OWN_WRITES[source or "element"]))
                routes.append(declared(
                    f"{event}_{carrier}_{f'wrong_{source}' if source else 'right'}", functions,
                    (f"int n = 1;\n  {begin[0]}", f"let n = 1;\n  {begin[1]}"),
                    (f"{hold} = make(own);\n  {step[0]}\n  {reads[0]}", f"let r = make(&own);\n  {step[1]}\n  {reads[1]}"),
                    bool(source), f"{event}_{carrier}_right", "own_storage_given"))
    # Another function reads the owner, and its own signature is right.
    for source, (place, rust_place) in {**OWN_SOURCES, "": ("own.link", "*own.link")}.items():
        near = "b" if source else "a"
        functions = (f"{OWN_CLASSES[0]}int&<{near}> look<lifetime a, lifetime b>(Owning<a>&<b> own) {{ return {place}; }}\n"
                     "int&<a> make<lifetime a>(Owning<a>& own) { return look(own); }",
                     f"{OWN_CLASSES[1]}fn look<'a, 'b>(own: &'b Owning<'a>) -> &'{near} i32 {{ &{rust_place} }}\n"
                     "fn make<'a>(own: &Owning<'a>) -> &'a i32 { look(own) }")
        routes.append(declared(f"relayed_{f'wrong_{source}' if source else 'right'}", functions,
                               ("int n = 1;\n  Owning<_> own{n};", "let n = 1;\n  let own = Owning::new(&n);"),
                               ("int& r = make(own);\n  int m = r;", "let r = make(&own);\n  let m = *r;"), bool(source),
                               "relayed_right", "own_storage_given"))
    return tuple(routes)


# The same with a right signature: the result borrows the owner itself, so its caller is wrong
# when the owner changes, moves or ends while the result is in use (issue #1496).
def own_storage_lent() -> tuple[Route, ...]:
    routes = []
    for carrier, (gti, kind, value, read, rust, rust_kind, rust_value, rust_read) in OWN_CARRIERS.items():
        text = "text" in carrier
        owner, given = ("Naming", ('"abc"', '"abc"')) if text else ("Owning", ("n", "&n"))
        # Two carriers meet every source, the others a plain field and an element behind a list.
        sources = {"field": ("own.text.view()", "own.text")} if text else \
            OWN_SOURCES if carrier in ("reference", "class") else {k: OWN_SOURCES[k] for k in ("field", "element")}
        hold = "int& r" if carrier == "reference" else "auto r"
        reads = f"int m = {read};", f"let m = {rust_read};"

        def add(source: str, places: tuple[str, str], event: str, wrong: bool, early: bool) -> None:
            near = "b" if source else "a"
            functions = (
                f"{OWN_CLASSES[0]}{gti}{kind.replace('<a>', f'<{near}>')} make<lifetime a, lifetime b>({owner}<a>&<b> own) "
                f"{{ return {value.replace('$', places[0])}; }}\nvoid take({owner}<_> own) {{}}\n",
                f"{OWN_CLASSES[1]}{rust}fn make<'a, 'b>(own: &'b {owner}<'a>) -> {rust_kind.replace(chr(39) + 'a', chr(39) + near)} "
                f"{{ {rust_value.replace('$', places[1])} }}\nfn take(_own: {owner}) {{}}\n")
            result = f"{hold} = make(own);", "let r = make(&own);"
            if event == "ends":
                # The owner ends when `leave` returns. The right one reads the result there.
                parameter = ("std::string_view<a> n", "n: &'a str") if text else ("int&<a> n", "n: &'a i32")
                inside = f"{owner}<_> own{{n}};", f"let own = {owner}::new(n);"
                if early:
                    functions = (f"{functions[0]}int leave<lifetime a>({parameter[0]}) {{ {inside[0]} {result[0]} {reads[0]} return m; }}",
                                 f"{functions[1]}fn leave<'a>({parameter[1]}) -> i32 {{ {inside[1]} {result[1]} {reads[1]} m }}")
                    use = f"int m = leave({given[0]});", f"let m = leave({given[1]});"
                else:
                    functions = (f"{functions[0]}{kind} leave<lifetime a>({parameter[0]}) {{ {inside[0]} return make(own); }}",
                                 f"{functions[1]}fn leave<'a>({parameter[1]}) -> {rust_kind} {{ {inside[1]} make(&own) }}")
                    use = f"{hold} = leave({given[0]});\n  {reads[0]}", f"let r = leave({given[1]});\n  {reads[1]}"
                start = "int n = 1;", "let n = 1;"
            else:
                start = (f"int n = 1;\n  mut {owner}<_> own{{{given[0]}}};", f"let n = 1;\n  let mut own = {owner}::new({given[1]});")
                ending = ("take(std::move(own));", "take(own);") if event == "moved" else \
                    ('own.text = std::string("other");', 'own.text = String::from("other");') if text else \
                    ("own.nums.push_back(4);", "own.nums.push(4);") if event == "grown" else OWN_WRITES[source or "field"]
                use = tuple(f"{one}\n  " + (f"{last}\n  {end}" if early else f"{end}\n  {last}")
                            for one, last, end in zip(result, reads, ending))
            # A read that sees the change ends the program with an error, so that running it shows the mistake.
            first = 3 if source or text else 1
            use = f"{use[0]}\n  if (m != {first}) {{ return 9; }}", f"{use[1]}\n  if m != {first} {{ std::process::exit(9); }}"
            name = f"{carrier}_{event}_{source or 'link'}"
            routes.append(declared(f"{name}_{'wrong' if wrong else 'early_right' if early else 'right'}", functions, start, use,
                                   wrong, f"{name}_early_right", "own_storage_lent"))

        for event in ("written", "moved", "ends"):
            for source, places in sources.items():
                add(source, places, event, True, False)
                add(source, places, event, False, True)
            # What the owner borrows is not the owner: this result may stay.
            add("", ("own.link", "own.link" if text else "*own.link"), event, False, False)
        if "element" in sources:
            add("element", OWN_SOURCES["element"], "grown", True, False)
            add("element", OWN_SOURCES["element"], "grown", False, True)
    return tuple(routes)


# The same without a written lifetime (issue #1530). Such a result borrows the receiver of a method and the
# reference parameter of a function. Rust calls some of these functions ambiguous, so its text names the lifetime.
# How `get` is declared: is it a method, does it change the owner, and what else does it take.
UNWRITTEN_GETTERS = {
    "one": (False, False, ""), "mut_one": (False, True, ""), "extra": (False, False, "text"),
    "generic": (False, False, "generic"), "method": (True, False, ""), "mut_method": (True, True, ""),
    "method_extra": (True, False, "text"), "mut_method_extra": (True, True, "text")}


def own_storage_unwritten() -> tuple[Route, ...]:
    routes = []
    more = {"": (("", ""), ("", ""), ("", "")),
            "text": (("std::string_view q", "_q: &str"), ("zt", "zt"),
                     ('std::string zo{"zz"};\n  std::string_view zt = zo.view();\n  ', 'let zo = String::from("zz");\n  let zt = zo.as_str();\n  ')),
            "generic": (("T& other", "_other: &T"), ("z", "&z"), ("int z = 9;\n  ", "let z = 9;\n  "))}
    for form, (method, changes, extra) in UNWRITTEN_GETTERS.items():
        parameter, argument, before = more[extra]
        # The text of an owner that borrows a text, and of one that borrows a number.
        kinds_of = [(name, name, "Naming" if "text" in name else "Owning") for name in OWN_CARRIERS if name != "nested_enum"]
        for label, carrier, owner in kinds_of + [(f"{name}_beside_number", name, "Owning") for name, _, of in kinds_of if of == "Naming"]:
            gti, kind, value, read, rust, rust_kind, rust_value, rust_read = OWN_CARRIERS[carrier]
            text = "text" in carrier
            given = ('"abc"', '"abc"') if owner == "Naming" else ("n", "&n")
            # An older rule refuses a view that is made and wrapped in one step from a `mut` owner or
            # beside a number, so the text goes through a function and a local.
            place = ("pick(own.text)" if carrier == "text" else "t", "own.text") if text else OWN_SOURCES["element"]
            first_text = "std::string_view t = pick(own.text); " if text and carrier != "text" else ""
            bodies = value.replace("$", place[0]), rust_value.replace("$", place[1])
            kinds = kind.replace("<a>", ""), rust_kind.replace("'a", "'b")
            change, rust_change = " mut" if changes else "", "&'b mut" if changes else "&'b"
            classes = OWN_CLASSES
            if text and owner == "Owning":
                classes = (classes[0].replace("  Owning(", '  mut std::string text = std::string("abc");\n  Owning('),
                           classes[1].replace("base: Lowest }\n", "base: Lowest, text: String }\n")
                           .replace("base: Lowest { low: 3 } }", 'base: Lowest { low: 3 }, text: String::from("abc") }'))
            if method:
                own = [body.replace("own.", here) for body, here in zip(bodies, ("this.", "self."))]
                constructor = f"  {owner}("
                text_ = [f"  {kinds[0]} get({parameter[0]}){change} {{ {first_text.replace('own.', 'this.')}return {own[0]}; }}\n",
                         f"impl<'a> {owner}<'a> {{ fn get<'b>({rust_change} self{', ' + parameter[1] if extra else ''}) -> {kinds[1]} {{ {own[1]} }} }}\n"]
                # The class of the result comes before the owner, whose method names it.
                at = classes[0].index(f"class {owner}<")
                inside = classes[0].index(constructor, at)
                functions = [classes[0][:at] + gti + classes[0][at:inside] + text_[0] + classes[0][inside:], classes[1] + rust + text_[1]]
                call = f"own.get({argument[0]})", f"own.get({argument[1]})"
            else:
                generic = ("<T>", ", T") if extra == "generic" else ("", "")
                head = f"{kinds[0]} get({change[1:] + ' ' if changes else ''}{owner}& own"
                if generic[0]:  # Two parameters may borrow, so the result's lifetime must be written, as in Rust.
                    head = f"{kind.replace('<a>', '<b>')} get<lifetime b, T>({owner}<_>&<b> own"
                    bodies = bodies[0].replace("<_>", "<b>"), bodies[1]
                functions = [f"{classes[0]}{gti}{head}{', ' + parameter[0] if extra else ''}) {{ {first_text}return {bodies[0]}; }}\n",
                             f"{classes[1]}{rust}fn get<'b{generic[1]}>(own: {rust_change} {owner}<'_>"
                             f"{', ' + parameter[1] if extra else ''}) -> {kinds[1]} {{ {bodies[1]} }}\n"]
                more_ = [", " + one if extra else "" for one in argument]
                call = f"get(own{more_[0]})", f"get({'&mut' if changes else '&'}{' ' if changes else ''}own{more_[1]})"
            if text:
                functions[0] = "import std.string;\nimport std.string_view;\nstd::string_view<b> pick<lifetime b>(std::string&<b> x) { return x.view(); }\n" + functions[0]
            functions = functions[0] + f"void take({owner}<_> own) {{}}\n", functions[1] + f"fn take(_own: {owner}) {{}}\n"
            hold = "int& r" if carrier == "reference" else "auto r"
            reads = f"int m = {read};", f"let m = {rust_read};"
            made = f"mut {owner}<_> own{{{given[0]}}};", f"let mut own = {owner}::new({given[1]});"
            start = f"{before[0]}int n = 1;", f"{before[1]}let n = 1;"
            result = f"{hold} = {call[0]};", f"let r = {call[1]};"
            ends = {"changed": ('own.text = std::string("another text that is long enough to be on the heap");',
                                'own.text = String::from("another text that is long enough to be on the heap");') if text else
                    ("for (mut int i = 0; i < 99; ++i) { own.nums.push_back(5); }", "for _ in 0..99 { own.nums.push(5); }"),
                    "moved": ("take(std::move(own));", "take(own);")}
            for event, ending in ends.items():
                for early in (False, True):
                    use = tuple("\n  ".join((one, first, first_ending) if early else (one, first_ending, first))
                                for one, first, first_ending in zip(result, reads, ending))
                    routes.append(declared(f"{form}_{label}_{event}_{'early_right' if early else 'wrong'}", functions,
                                           tuple("\n  ".join(pair) for pair in zip(start, made)), use, not early,
                                           f"{form}_{label}_{event}_early_right", "own_storage_unwritten"))
            if carrier in ("reference", "enum"):  # It can't be given a new value.
                continue
            first = value.replace("$", '"x"' if text else "n"), rust_value.replace("&$", '"x"' if text else "&n")
            kept = f"mut {kind.replace('<a>', '<_>')} r = {first[0]};", f"let mut r = {first[1]};"
            inner = [f"{{\n    {one}\n    r = {call_};" for one, call_ in zip(made, call)]
            for early in (False, True):
                use = tuple(f"{one}\n    {last}\n  }}" if early else f"{one}\n  }}\n  {last}" for one, last in zip(inner, reads))
                if early:
                    use = use[0].replace("int m = ", "m = "), use[1].replace("let m = ", "m = ")
                    kept_ = f"{kept[0]}\n  mut int m = 0;", f"{kept[1]}\n  let mut m = 0;"
                else:
                    kept_ = kept
                routes.append(declared(f"{form}_{label}_ended_{'early_right' if early else 'wrong'}", functions,
                                       tuple("\n  ".join(pair) for pair in zip(start, kept_)), use, not early,
                                       f"{form}_{label}_ended_early_right", "own_storage_unwritten"))
    return tuple(routes)


GIVEN_STORAGE = Group(
    "A function that gives out the storage of an owner with the lifetime of what the owner borrows is wrong, "
    "whatever carries the reference out. With the lifetime of the borrow of the owner it is right, and its callers must "
    "keep the owner as it is.",
    (Shape("own_storage_given", own_storage_given()), Shape("own_storage_lent", own_storage_lent()),
     Shape("own_storage_unwritten", own_storage_unwritten())))


# Functions that a constant runs. Each has one branch that borrows and that no constant reaches, so
# the evaluation of the constant never sees the mistake. In a call, `$` is its argument.
CONSTANT_FUNCTIONS = {
    "plain": ("constexpr int pick(int x) {{ {} }}", "const fn pick(x: i32) -> i32 {{ {} }}", "pick($)", "pick($)"),
    "generic": ("constexpr int pick<T>(int x) {{ {} }}", "const fn pick<T>(x: i32) -> i32 {{ {} }}", "pick<int>($)", "pick::<i32>($)"),
    "generic_value": ("constexpr int pick<uint64_t N>(int x) {{ {} }}", "const fn pick<const N: usize>(x: i32) -> i32 {{ {} }}",
                      "pick<4>($)", "pick::<4>($)"),
    "method": ("class Has {{\npublic:\n  static constexpr int pick(int x) {{ {} }}\n}};",
               "struct Has;\nimpl Has {{ const fn pick(x: i32) -> i32 {{ {} }} }}", "Has::pick($)", "Has::pick($)"),
    "generic_method": ("class Has {{\npublic:\n  static constexpr int pick<T>(int x) {{ {} }}\n}};",
                       "struct Has;\nimpl Has {{ const fn pick<T>(x: i32) -> i32 {{ {} }} }}", "Has::pick<int>($)", "Has::pick::<i32>($)"),
}
# Declarations and statements that use the constant, in GTI and in Rust. `$1` and `$2` call the function.
CONSTANT_USES = {
    "variable": (("constexpr int four = $1;", "const FOUR: i32 = $1;"), ("int m = four;", "let m = FOUR;")),
    "local": (("", ""), ("constexpr int m = $1;", "const M: i32 = $1;")),
    "static_assert": (("", ""), ("static_assert($1 == 1);", "const _: () = assert!($1 == 1);")),
    "class_static_assert": (("class Asks {\npublic:\n  static_assert($1 == 1);\n};", "struct Asks;\nimpl Asks { const OK: () = assert!($1 == 1); }"),
                            ("", "let _ = Asks::OK;")),
    "class_constant": (("class Holds {\npublic:\n  static constexpr int four = $1;\n};", "struct Holds;\nimpl Holds { const FOUR: i32 = $1; }"),
                       ("int m = Holds::four;", "let m = Holds::FOUR;")),
    "extent": (("constexpr uint64_t size = uint64_t($2);", "const SIZE: usize = $2 as usize;"),
               ("int all[size] = {0, 0};\n  int m = all[0];", "let all: [i32; SIZE] = [0, 0];\n  let m = all[0];")),
    "branch": (("", ""), ("mut int m = 0;\n  if constexpr ($1 == 1) { m = 1; }", "let mut m = 0;\n  if const { $1 == 1 } { m = 1; }")),
    "parameter_default": (("int add(int a, int b = $1) { return a + b; }", "fn add(a: i32, b: i32) -> i32 { a + b }"),
                          ("int m = add(1);", "let m = add(1, $1);")),
    "unused_default": (("int add(int a, int b = $1) { return a + b; }", "fn add(a: i32, b: i32) -> i32 { a + b }\nfn unused() -> i32 { add(1, $1) }"),
                       ("int m = add(1, 1);", "let m = add(1, 1);")),
    "field_default": (("class Made {\npublic:\n  int four = $1;\n  Made() {}\n};", "struct Made { four: i32 }\nimpl Made { fn new() -> Self { Made { four: $1 } } }"),
                      ("Made made{};\n  int m = made.four;", "let made = Made::new();\n  let m = made.four;")),
    "unbuilt_field": (("class Made {\npublic:\n  int four = $1;\n  Made() {}\n};", "struct Made { four: i32 }\nimpl Made { fn new() -> Self { Made { four: $1 } } }"),
                      ("", "")),
    "concept": (("constexpr bool holds<T>() { return $1 == 1; }\nconcept fits<T> = holds<T>();\nint take<fits T>(T x) { return 1; }",
                 "const fn holds<T>() -> bool { $1 == 1 }\nfn take<T>(x: T) -> i32 { const { assert!(holds::<i32>()) }; 1 }"), ("int m = take(1);", "let m = take(1);")),
}
# The branch that no constant reaches: a borrow, what ends it, and the read of the borrow.
CONSTANT_BRANCH = (("mut int y = x;", "let mut y = x;"), ("int& r = y;", "let r = &y;"), ("y = 5;", "y = 5;"),
                   ("return r;", "return *r;"), ("int got = r;", "let got = *r;"), ("return got;", "return got;"))


def constant_only() -> tuple[Route, ...]:
    routes = []
    start, borrow, write, late, early, last = CONSTANT_BRANCH
    for kind, (gti, rust, call, rust_call) in CONSTANT_FUNCTIONS.items():
        for use, (declares, steps) in CONSTANT_USES.items():
            # Nothing makes an instance here, and GTI judges instances only.
            if use == "unused_default" and kind.startswith("generic"):
                continue
            for right in (False, True):
                bodies = [f"if (x == 1000) {{ {' '.join((start[i], borrow[i], *((early[i], write[i], last[i]) if right else (write[i], late[i]))))} }} "
                          + ("return x;", "x")[i] for i in (0, 1)]
                bodies[1] = bodies[1].replace("if (x == 1000)", "if x == 1000")
                calls = [[one.replace("$", str(value)) for value in (1, 2)] for one in (call, rust_call)]
                fill = lambda pair: tuple(text.replace("$1", calls[i][0]).replace("$2", calls[i][1]) for i, text in enumerate(pair))
                functions = [f"{one.format(body)}\n{more}" for one, body, more in zip((gti, rust), bodies, fill(declares))]
                name = f"{kind}_{use}"
                routes.append(declared(f"{name}_{'right' if right else 'wrong'}", tuple(functions), ("int n = 1;", "let n = 1;"),
                                       fill(steps), not right, f"{name}_right", "constant_only"))
    return tuple(routes)


CONSTANTS = Group(
    "A function that only a constant runs is judged as any other. The evaluation of the constant sees the branches "
    "that it takes, and not the others.",
    (Shape("constant_only", constant_only(), approximate="Rust has no defaults and no concepts"),))


# What is borrowed, by what ends it. Each place is an owner `$` with a part inside it.
# The declarations, the type, a new value, a reference to the part, a write to the part, and
# what empties or grows the owner, each in GTI and in Rust. `k` is an int that outlives it all.
PART_OF = {
    "payload": (
        ("enum class Pay { none, some(int value) };\nint&<a> inner<lifetime a>(Pay&<a> e, int&<a> k) {\n"
         "  switch (e) { case Pay::some(auto& v): return v; case Pay::none: return k; }\n}",
         "enum Pay { None, Some(i32) }\nfn inner<'a>(e: &'a Pay, k: &'a i32) -> &'a i32 { match e { Pay::Some(v) => v, Pay::None => k } }"),
        ("Pay", "Pay"), ("Pay::some(3)", "Pay::Some(3)"), ("inner($, k)", "inner(&$, &k)"), None, ("$ = Pay::none;", "$ = Pay::None;")),
    "array": (("", ""), ("std::array<int, 2>", "[i32; 2]"), ("std::array<int, 2>({3, 3})", "[3, 3]"), ("$[0u64]", "&$[0]"),
              ("$[0u64] = 4;", "$[0] = 4;"), None),
    "vector": (("std::vector<int> three() { mut std::vector<int> all{}; all.push_back(3); return all; }", "fn three() -> Vec<i32> { vec![3] }"),
               ("std::vector<int>", "Vec<i32>"), ("three()", "three()"), ("$[0u64]", "&$[0]"), ("$[0u64] = 4;", "$[0] = 4;"),
               ("$.clear();", "$.clear();")),
    "deque": (("std::deque<int> three() { mut std::deque<int> all{}; all.push_back(3); return all; }",
               "fn three() -> std::collections::VecDeque<i32> { std::collections::VecDeque::from([3]) }"),
              ("std::deque<int>", "std::collections::VecDeque<i32>"), ("three()", "three()"), ("$.front()", "$.front().unwrap()"),
              None, ("$.push_front(4);", "$.push_front(4);")),
    "map": (("std::map<int, int> three() { mut std::map<int, int> all{}; all.insert(1, 3); return all; }",
             "fn three() -> std::collections::BTreeMap<i32, i32> { std::collections::BTreeMap::from([(1, 3)]) }"),
            ("std::map<int, int>", "std::collections::BTreeMap<i32, i32>"), ("three()", "three()"), ("$.at(1)", "&$[&1]"),
            ("$.insert_or_assign(1, 4);", "$.insert(1, 4);"), ("$.erase(1);", "$.remove(&1);")),
    "optional": (("", ""), ("std::optional<int>", "Option<i32>"), ("std::optional<int>(3)", "Some(3)"), ("$.value()", "$.as_ref().unwrap()"),
                 None, ("$ = std::optional<int>();", "$ = None;")),
    "expected": (("expected<int, int> good() { return 3; }", "fn good() -> Result<i32, i32> { Ok(3) }"),
                 ("expected<int, int>", "Result<i32, i32>"), ("good()", "good()"), ("$.value()", "$.as_ref().unwrap()"), None, None),
    "unique": (("", ""), ("std::unique_ptr<int>", "Box<i32>"), ("std::make_unique<int>(3)", "Box::new(3)"), ("*$", "&*$"),
               ("*$ = 4;", "*$ = 4;"), None),
    "shared": (("", ""), ("std::shared_ptr<int>", "std::rc::Rc<i32>"), ("std::make_shared<int>(3)", "std::rc::Rc::new(3)"), ("*$", "&*$"),
               None, None),
    "pair": (("", ""), ("std::pair<int, int>", "(i32, i32)"), ("std::make_pair(3, 3)", "(3, 3)"), ("$.first", "&$.0"),
             ("$.first = 4;", "$.0 = 4;"), None),
    "base": (("class Lower {\npublic:\n  mut int low = 3;\n  Lower() = default;\n};\nclass Upper : public Lower {\npublic:\n  Upper() : Lower() {}\n};",
              "struct Lower { low: i32 }\nstruct Upper { base: Lower }\nfn upper() -> Upper { Upper { base: Lower { low: 3 } } }"),
             ("Upper", "Upper"), ("Upper()", "upper()"), ("$.low", "&$.base.low"), ("$.low = 4;", "$.base.low = 4;"), None),
    "inline_array": (("struct Row { mut int cells[2] = {3, 3}; Row() = default; };",
                      "struct Row { cells: [i32; 2] }\nfn row() -> Row { Row { cells: [3, 3] } }"),
                     ("Row", "Row"), ("Row()", "row()"), ("$.cells[0]", "&$.cells[0]"), ("$.cells[0] = 4;", "$.cells[0] = 4;"), None)}
COPIED_IN_RUST = ("array", "optional", "expected", "pair")  # a move of an int's owner leaves it as it was
PART_HOLDS = (
    "".join(f"import std.{name};\n" for name in ("array", "deque", "map", "memory", "optional", "panic")) +
    "struct Holds<lifetime a> { int&<a> value; Holds(int&<a> value) : value(value) {} };\nint seen(Holds& h) { return h.value; }\n"
    "class Late<lifetime a> {\npublic:\n  mut Holds<a> item;\n  Late(Holds<a> item) : item(item) {}\n  ~Late() { int last = this.item.value; }\n};\n",
    "#[derive(Clone, Copy)]\nstruct Holds<'a> { value: &'a i32 }\nfn seen(h: &Holds) -> i32 { *h.value }\n"
    "struct Late<'a> { item: Holds<'a> }\nimpl<'a> Drop for Late<'a> { fn drop(&mut self) { let _last = *self.item.value; } }\n")


def place_ends() -> tuple[Route, ...]:
    routes = []
    for place, (declares, kinds, new, part, write, changes) in PART_OF.items():
        part = [text.replace("$", "x") for text in part]
        make = f"mut {kinds[0]} x = {new[0]};", f"let mut x = {new[1]};"
        fixed = f"{kinds[0]} x = {new[0]};", f"let x = {new[1]};"
        hold = f"Holds<_>({part[0]})", f"Holds {{ value: {part[1]} }}"
        # In a function `k` is a reference already.
        inner = hold[0], hold[1].replace("&k", "k")
        outer = "Holds<_>(k)", "Holds { value: &k }"
        near = "Holds<_>(k)", "Holds { value: k }"
        functions = f"{PART_HOLDS[0]}{declares[0]}\nvoid take({kinds[0]} x) {{}}\n", f"{PART_HOLDS[1]}{declares[1]}\nfn take(_x: {kinds[1]}) {{}}\n"
        start = "int n = 1;\n  int k = n;", "let n = 1;\n  let k = n;"

        def add(end: str, wrong: tuple[str, str], right: tuple[str, str], more: tuple = (("", ""), ("", ""))) -> None:
            for side, steps, extra in (("wrong", wrong, more[0]), ("right", right, more[1])):
                routes.append(declared(f"{place}_{end}_{side}", tuple(a + b for a, b in zip(functions, extra)), start, steps,
                                       side == "wrong", f"{place}_{end}_right", "place_end"))

        keep = f"mut Holds<_> h = {outer[0]};", f"let mut h = {outer[1]};"
        read = "int m = seen(h);", "let m = seen(&h);"
        add("scope", (f"{keep[0]}\n  {{ {fixed[0]} h = {hold[0]}; }}\n  {read[0]}", f"{keep[1]}\n  {{ {fixed[1]} h = {hold[1]}; }}\n  {read[1]}"),
            (f"{keep[0]}\n  mut int m = 0;\n  {{ {fixed[0]} h = {hold[0]}; m = seen(h); }}",
             f"{keep[1]}\n  let mut m = 0;\n  {{ {fixed[1]} h = {hold[1]}; m = seen(&h); }}"))
        add("loop_step",
            (f"{keep[0]}\n  mut int m = 0;\n  for (mut int i = 0; i < 2; ++i) {{ m = m + seen(h); {fixed[0]} h = {hold[0]}; }}",
             f"{keep[1]}\n  let mut m = 0;\n  for _ in 0..2 {{ m += seen(&h); {fixed[1]} h = {hold[1]}; }}"),
            (f"{keep[0]}\n  mut int m = 0;\n  for (mut int i = 0; i < 2; ++i) {{ {fixed[0]} h = {hold[0]}; m = m + seen(h); }}",
             f"{keep[1]}\n  let mut m = 0;\n  for _ in 0..2 {{ {fixed[1]} h = {hold[1]}; m += seen(&h); }}"))
        leave = [(f"Holds<a> leave<lifetime a>(int&<a> k, bool c) {{\n  {fixed[0]}\n  Holds<_> h = {inner[0]};\n  if (c) {{ return {result[0]}; }}\n"
                  f"  int m = seen(h);\n  return {near[0]};\n}}\n",
                  f"fn leave<'a>(k: &'a i32, c: bool) -> Holds<'a> {{\n  {fixed[1]}\n  let h = {inner[1]};\n  if c {{ return {result[1]}; }}\n"
                  f"  let _m = seen(&h);\n  {near[1]}\n}}\n") for result in (("h", "h"), near)]
        use = "Holds<_> h = leave(k, false);\n  int m = seen(h);", "let h = leave(&k, false);\n  let m = seen(&h);"
        add("early_return", use, use, tuple(leave))
        panics = [(f"void stop<lifetime a>(mut Holds<a>& to, int&<a> k) {{\n  {fixed[0]}\n  to = {value[0]};\n  std::panic(\"no\");\n}}\n",
                   f"fn stop<'a>(to: &mut Holds<'a>, k: &'a i32) {{\n  {fixed[1]}\n  *to = {value[1]};\n  panic!(\"no\");\n}}\n")
                  for value in (inner, near)]
        panicked = (f"{keep[0]}\n  if (k == 4) {{ stop(h, k); }}\n  {read[0]}", f"{keep[1]}\n  if k == 4 {{ stop(&mut h, &k); }}\n  {read[1]}")
        add("panic", panicked, panicked, tuple(panics))
        # The holder is destroyed after the owner, and its destructor reads. The Rust programs end
        # in `exit`, which destroys nothing in `main`.
        late = f"mut Late<_> late = Late<_>({near[0]});", f"let mut late = Late {{ item: {near[1]} }};"
        after = f"late.item = {inner[0]};\n  return seen(late.item);", f"late.item = {inner[1]};\n  seen(&late.item)"
        runs = [tuple(f"{head}\n  {steps[order[0]]}\n  {steps[order[1]]}\n  {last}\n}}\n" for head, steps, last in (
            ("int run(int& k) {", (late[0], fixed[0]), after[0]), ("fn run(k: &i32) -> i32 {", (late[1], fixed[1]), after[1])))
            for order in ((0, 1), (1, 0))]
        use = "int m = run(k);", "let m = run(&k);"
        add("destructor", use, use, tuple(runs))
        # What a statement does to the owner.
        ends = {"moved": ("take(std::move(x));", "take(x);"), "replaced": (f"x = {new[0]};", f"x = {new[1]};"),
                "swapped": (f"mut {kinds[0]} y = {new[0]};\n  std::swap(x, y);", f"let mut y = {new[1]};\n  std::mem::swap(&mut x, &mut y);"),
                "exchanged": (f"{kinds[0]} y = std::exchange(x, {new[0]});", f"let _y = std::mem::replace(&mut x, {new[1]});")}
        if write:
            ends["written"] = tuple(text.replace("$", "x") for text in write)
        if changes:
            ends["emptied"] = tuple(text.replace("$", "x") for text in changes)
        taken = f"{make[0]}\n  Holds<_> h = {hold[0]};", f"{make[1]}\n  let h = {hold[1]};"
        if place in COPIED_IN_RUST:
            del ends["moved"]
        for end, step in ends.items():
            add(end, tuple(f"{a}\n  {b}\n  {c}" for a, b, c in zip(taken, step, read)),
                tuple(f"{a}\n  {c}\n  {b}" for a, b, c in zip(taken, step, read)))
    return tuple(routes)


PLACES_AND_ENDS = Group(
    "Rust has the same kinds of place: an enum payload, an array, a list, a map, an `Option`, a `Result`, a `Box`, an `Rc`, "
    "a tuple and a nested struct. A base class is a field.", (Shape("place_end", place_ends()),))


# A conversion that loses a need. The target of a call keeps its argument, so the argument has to
# live long enough, and the type it is converted to does not say so. By what the argument has to
# outlive, by the conversion and by what is converted. Rust writes the need that GTI infers.
NEED_CLASSES = (
    "import std.functional;\nimport std.string;\n"
    "class Keep<lifetime a> {\n  mut std::string_view<a> text;\npublic:\n  Keep(std::string_view<a> text) : text(text) {}\n"
    "  void put(std::string_view<a> next) mut { this.text = next; }\n  std::string_view<a> get() { return this.text; }\n};\n",
    "struct Keep<'a> { text: &'a str }\nimpl<'a> Keep<'a> {\n  fn new(text: &'a str) -> Self { Keep { text } }\n"
    "  fn put(&mut self, next: &'a str) { self.text = next; }\n  fn get(&self) -> &'a str { self.text }\n}\n")
# The callable's type, whether it changes what it captures, the call, and what is read after it.
NEEDS = {
    "static": (("std::string_view<static>(std::string_view)", "(&str) -> &'static str"), False,
               ("kept = call(text.view());", "kept = call(&text);"),
               ('mut std::string_view<static> kept = "none";', 'let mut kept: &\'static str = "none";'), ("kept", "kept")),
    "parameter": (("void(mut Keep&, std::string_view)", "(&mut Keep, &str)"), False,
                  ("call(keep, text.view());", "call(&mut keep, &text);"),
                  ('mut Keep<_> keep{"none"};', 'let mut keep = Keep::new("none");'), ("keep.get()", "keep.get()")),
    "capture": (("void(std::string_view) mut", "(&str)"), True, ("call(text.view());", "call(&text);"),
                ('mut Keep<_> keep{"none"};', 'let mut keep = Keep::new("none");'), ("keep.get()", "keep.get()"))}
# The parameters and body of a target: one that keeps the argument, one that only reads it.
NEED_BODIES = {
    "static": (("(std::string_view x) -> std::string_view<static>", "(x: &'static str) -> &'static str", "(x: &str) -> &'static str"),
               ('mut Keep<static> own{"none"}; own.put(x); return own.get();', "let mut own: Keep<'static> = Keep::new(\"none\"); own.put(x); own.get()"),
               ('uint64_t size = x.size(); return "none";', 'let _size = x.len(); "none"')),
    "parameter": (("(mut Keep& to, std::string_view x) -> void", "<'a>(to: &mut Keep<'a>, x: &'a str)", "(to: &mut Keep, x: &str)"),
                  ("to.put(x);", "to.put(x)"), ('uint64_t size = x.size(); to.put("none");', 'let _size = x.len(); to.put("none")')),
    "capture": (("(std::string_view x) -> void", "(x: &str)", "(x: &str)"),
                ("keep.put(x);", "keep.put(x)"), ('uint64_t size = x.size(); keep.put("none");', 'let _size = x.len(); keep.put("none")'))}
CONVERSIONS = {
    "function_ptr": ("std::function_ptr<$t> call{$v};", "let call: fn$t = $v;"),
    "function_ref": ("$mauto from = $v;\n  $mstd::function_ref<$t> call{from};", "let $mfrom = $v;\n  let $mcall: &$mdyn $f$t = &$mfrom;"),
    "function": ("std::function<$t> call{$v};", "let call: Box<dyn Fn$t> = Box::new($v);"),
    "move_only": ("$mstd::move_only_function<$t> call{$v};", "let $mcall: Box<dyn $f$t + '_> = Box::new($v);"),
    "generic": ("", "")}


def lost_needs() -> tuple[Route, ...]:
    routes = []
    for need, (kinds, changes, call, begin, end) in NEEDS.items():
        (header, written, plain), *bodies = NEED_BODIES[need]
        parameters, result = header.split(" -> ")
        for source in ("closure", "object") if changes else ("function", "closure", "capturing", "method", "object"):
            for conversion, texts in CONVERSIONS.items():
                # GTI-S2018: no owner of a callable keeps a borrow. The LLVM backend can't refer to
                # a plain function through `std::function_ref` yet (O-LLVM-05).
                if (source, conversion) == ("function", "function_ref") \
                        or conversion == "function_ptr" and source in ("capturing", "object") \
                        or changes and conversion not in ("function_ref", "generic"):
                    continue
                for side, body in zip(("wrong", "right"), bodies):
                    types = written if side == "wrong" else plain
                    gti, rust = "", ""
                    # A closure in Rust can't bind a lifetime by name, and this one needs none.
                    value = (f"[{'mut &keep' if changes else 'k' if source == 'capturing' else ''}]{parameters}"
                             f"{'' if result == 'void' else f' -> {result}'} {{ {'int own_k = k; ' * (source == 'capturing')}{body[0]} }}",
                             f"|{(plain if need == 'parameter' else types).split(')')[0][1:]}|"
                             f"{types.split(')')[-1]} {{ {'let _k = k; ' * (source == 'capturing')}{body[1]} }}")
                    if source == "function":
                        gti, rust = f"{result} target{parameters} {{ {body[0]} }}\n", f"fn target{types} {{ {body[1]} }}\n"
                        value = "target", "target"
                    elif source == "method":
                        # A method is no value, so a closure calls it.
                        gti = f"struct Kit {{ Kit() = default; {result} target{parameters} {{ {body[0]} }} }};\n"
                        rust = f"struct Kit;\nimpl Kit {{ fn target{types.replace('(', '(&self, ', 1)} {{ {body[1]} }} }}\n"
                        given = "to, x" if need == "parameter" else "x"
                        value = (f"[]{parameters}{'' if result == 'void' else f' -> {result}'} "
                                 f"{{ Kit kit{{}}; {'return ' * (result != 'void')}kit.target({given}); }}",
                                 f"|{(plain if need == 'parameter' else types).split(')')[0][1:]}|{types.split(')')[-1]} {{ Kit.target({given}) }}")
                    elif source == "object" and changes:
                        inside = [text.replace("keep.", "this.keep." if gti_side else "keep.") for gti_side, text in zip((1, 0), body)]
                        gti = (f"class Kit<lifetime a, lifetime b> {{\n  mut Keep<a>&<b> keep;\npublic:\n  Kit(mut Keep<a>&<b> keep) : keep(keep) {{}}\n"
                               f"  void operator(){parameters} mut {{ {inside[0]} }}\n}};\n")
                        rust = (f"struct Kit<'a, 'b> {{ keep: &'b mut Keep<'a> }}\nimpl Kit<'_, '_> {{\n"
                                f"  fn __gti_operator_call(&mut self, {types[1:]} {{ {inside[1].replace('keep.put', 'self.keep.put')} }}\n}}\n")
                        value = "Kit<_>(keep)", "{ let mut kit = Kit { keep: &mut keep }; move |x: &str| kit.__gti_operator_call(x) }"
                    elif source == "object":
                        gti = f"class Kit {{\npublic:\n  Kit() = default;\n  {result} operator(){parameters} {{ {body[0]} }}\n}};\n"
                        value = "Kit()", value[1]
                    marks = [{"$t": kinds[i], "$v": value[i], "$m": "mut " * changes, "$f": "FnMut" if changes else "Fn"} for i in (0, 1)]
                    made = tuple(re.sub(r"\$[tvmf]", lambda found: mark[found[0]], text) for mark, text in zip(marks, texts))
                    text = 'std::string text{"abcdefghijklmnopqrstuvwxyz0123456789"};', 'let text = String::from("abcdefghijklmnopqrstuvwxyz0123456789");'
                    steps = [f"{{\n  {one}\n  {{ {string} {use} }}\n  }}" for one, string, use in zip(made, text, call)]
                    if conversion == "generic":
                        keeps = {"static": ("mut std::string_view<static>& kept", "kept: &mut &'static str"),
                                 "parameter": ("mut Keep& keep", "keep: &mut Keep")}.get(need, ("", ""))
                        gti += (f"void run<F>({'mut ' * changes}F call{', ' * bool(keeps[0])}{keeps[0]}) {{ {text[0]} {call[0]} }}\n")
                        rust += (f"fn run<F: {'FnMut' if changes else 'Fn'}{kinds[1]}>({'mut ' * changes}call: F{', ' * bool(keeps[1])}{keeps[1]}) "
                                 f"{{ {text[1]} {call[1].replace('kept =', '*kept =').replace('&mut keep', 'keep')} }}\n")
                        given = {"static": (", kept", ", &mut kept"), "parameter": (", keep", ", &mut keep")}.get(need, ("", ""))
                        steps = [f"run({one}{more});" for one, more in zip(value, given)]
                    routes.append(declared(
                        f"{need}_{source}_{conversion}_{side}", (NEED_CLASSES[0] + gti, NEED_CLASSES[1] + rust),
                        (f"int n = 1;\n  int k = n;\n  {begin[0]}", f"let n = 1;\n  let k = n;\n  {begin[1]}"),
                        (f"{steps[0]}\n  int m = {end[0]}[0u64] == 'a' ? 1 : 2;", f"{steps[1]}\n  let m = {end[1]}.as_bytes()[0];"),
                        side == "wrong", f"{need}_{source}_{conversion}_right", "lost_need"))
    # The type behind an interface: a method that keeps the argument in its object, in another
    # argument, or where it has to be static.
    for need, (kinds, _, call, begin, end) in {**NEEDS, "this": NEEDS["capture"]}.items():
        if need == "capture":
            continue
        (header, written, plain), *bodies = NEED_BODIES["capture" if need == "this" else need]
        parameters, result = header.split(" -> ")
        own = need == "this"
        for side, body in zip(("wrong", "right"), bodies):
            types = written if side == "wrong" else plain
            receiver, more = ("&mut self, " if own else "&self, "), types.split("(")[0]
            inside = [text.replace("keep.put", "this.text.put" if i == 0 else "self.text.put") for i, text in enumerate(body)]
            gti = (f"interface Target {{ {result} target{parameters}{' mut' * own}; }};\n"
                   + (f"class Kit<lifetime a> : public Target {{\npublic:\n  mut Keep<a> text;\n  Kit(Keep<a> text) : text(text) {{}}\n" if own else
                      "class Kit : public Target {\npublic:\n  Kit() = default;\n")
                   + f"  {result} target{parameters}{' mut' * own} override {{ {inside[0]} }}\n}};\n")
            rust = (f"trait Target {{ fn target({receiver}{plain[1:]}; }}\n"
                    + ("struct Kit<'a> { text: Keep<'a> }\nimpl<'a> Target for Kit<'a> {" if own else "struct Kit;\nimpl Target for Kit {")
                    + f" fn target{more}({receiver}{types.split('(', 1)[1]} {{ {inside[1]} }} }}\n")
            string = 'std::string text{"abcdefghijklmnopqrstuvwxyz0123456789"};', 'let text = String::from("abcdefghijklmnopqrstuvwxyz0123456789");'
            use = tuple(text.replace("call(", "call.target(") for text in call)
            start = ('mut Kit<_> kit{Keep<_>("none")};', 'let mut kit = Kit { text: Keep::new("none") };') if own else \
                (f"{begin[0]}\n  Kit kit{{}};", f"{begin[1]}\n  let kit = Kit;")
            steps = f"{{ {'mut ' * own}Target& call = kit; {string[0]} {use[0]} }}", \
                f"{{ let call: &{'mut ' * own}dyn Target = &{'mut ' * own}kit; {string[1]} {use[1]} }}"
            last = ("kit.text.get()", "kit.text.get()") if own else end
            routes.append(declared(
                f"{need}_interface_{side}", (NEED_CLASSES[0] + gti, NEED_CLASSES[1] + rust),
                (f"int n = 1;\n  {start[0]}", f"let n = 1;\n  {start[1]}"),
                (f"{steps[0]}\n  int m = {last[0]}[0u64] == 'a' ? 1 : 2;", f"{steps[1]}\n  let m = {last[1]}.as_bytes()[0];"),
                side == "wrong", f"{need}_interface_right", "lost_need"))
    return tuple(routes)


LOST_NEEDS = Group(
    "Rust names in the target's type what an argument has to outlive, and a conversion to a type without it is an error. "
    "GTI infers it from the target's body.", (Shape("lost_need", lost_needs()),))


# A temporary and a branch in one statement ------------------------------------------

# A temporary ends with its statement, on every way out of it. The programs combine what makes
# one, each expression of the grammar that branches or leaves, where it stands, and what keeps
# the view. The valid program uses the view inside the statement.
STATEMENT = (
    "import std.optional;\nimport std.panic;\nimport std.string;\nimport std.string_view;\n"
    "struct V<lifetime a> { int&<a> value; V(int&<a> value) : value(value) {} };\nint seen(V& v) { return v.value; }\n"
    "struct W<lifetime a> { std::string_view<a> text; W(std::string_view<a> text) : text(text) {} };\n"
    "int seen(W& v) { return int(v.text.size()); }\n"
    "struct Box<lifetime a> { mut $V<a> item; Box($V<a> item) : item(item) {} };\n"
    "class Wrap<lifetime a> { public: int&<a> n; Wrap(int&<a> n) : n(n) {} V<a> view(int extra) { return V<_>(this.n); } "
    "V<_> own(int extra) { return V<_>(this.n); } };\n"
    "class Plain { public: int n; Plain(int n) : n(n) {} V<_> view(int extra) { return V<_>(this.n); } "
    "Wrap<_> wrap() { return Wrap<_>(this.n); } };\n"
    "class Loud { public: mut int n; Loud(int n) : n(n) {} ~Loud() { this.n = 0; } V<_> view(int extra) { return V<_>(this.n); } };\n"
    "class List { mut std::vector<int> all{}; public: List(int n) { this.all.push_back(n); } "
    "V<_> view(int extra) { return V<_>(this.all[0u64]); } };\n"
    "class Maybe { std::optional<int> one; public: Maybe(int n) : one(std::optional<int>(n)) {} "
    "V<_> view(int extra) { return V<_>(this.one.value()); } };\n"
    'class Fails { public: int n; Fails(int n) : n(n) { if (n > 5) { std::panic("no"); } } };\n'
    "Plain plain() { return Plain(4); }\nLoud loud() { return Loud(4); }\n"
    "std::vector<int> list() { mut std::vector<int> all{}; all.push_back(4); return all; }\n"
    "V<a> first<lifetime a>(std::vector<int>&<a> all, int extra) { return V<_>(all[0u64]); }\n"
    "V<a> inside<lifetime a>(std::optional<int>&<a> o, int extra) { return V<_>(o.value()); }\n"
    "W<a> text<lifetime a>(std::string_view<a> t, int extra) { return W<_>(t); }\n"
    "$V<a> pass<lifetime a>($V<a> v, int extra) { return v; }\n$V<a> later<lifetime a>(int extra, $V<a> v) { return v; }\n"
    "void put<lifetime a>(mut $V<a>& to, $V<a> v) { to = v; }\n"
    "expected<int, int> check(int n) { if (n > 5) { return unexpected(n); } return n; }\n"
    "expected<Plain, int> plain_or(int n) { if (n > 5) { return unexpected(n); } return Plain(n); }\n"
    "expected<Loud, int> loud_or(int n) { if (n > 5) { return unexpected(n); } return Loud(n); }\n"
    'int stops(int n) { if (n > 5) { std::panic("no"); } return n; }\n'
    "int num(bool b) { if (b) { return 1; } return 2; }\n#macro int early(int n) { if (n > 5) { return 3; } return n; }\n",
    "#[derive(Clone, Copy)]\nstruct V<'a> { value: &'a i32 }\nimpl<'a> V<'a> { fn seen(&self) -> i32 { *self.value } }\n"
    "#[derive(Clone, Copy)]\nstruct W<'a> { text: &'a str }\nimpl<'a> W<'a> { fn seen(&self) -> i32 { self.text.len() as i32 } }\n"
    "struct Holder<'a> { item: $V<'a> }\nstruct Wrap<'a> { n: &'a i32 }\n"
    "impl<'a> Wrap<'a> { fn view(&self, _e: i32) -> V<'a> { V { value: self.n } } fn own(&self, _e: i32) -> V<'_> { V { value: self.n } } }\n"
    "struct Plain { n: i32 }\nimpl Plain { fn new(n: i32) -> Self { Plain { n } } fn view(&self, _e: i32) -> V<'_> { V { value: &self.n } } "
    "fn wrap(&self) -> Wrap<'_> { Wrap { n: &self.n } } }\n"
    "struct Loud { n: i32 }\nimpl Drop for Loud { fn drop(&mut self) { self.n = 0; } }\n"
    "impl Loud { fn new(n: i32) -> Self { Loud { n } } fn view(&self, _e: i32) -> V<'_> { V { value: &self.n } } }\n"
    "struct List { all: Vec<i32> }\nimpl List { fn new(n: i32) -> Self { List { all: vec![n] } } fn view(&self, _e: i32) -> V<'_> { V { value: &self.all[0] } } }\n"
    "struct Maybe { one: Option<i32> }\nimpl Maybe { fn new(n: i32) -> Self { Maybe { one: Some(n) } } "
    "fn view(&self, _e: i32) -> V<'_> { V { value: self.one.as_ref().unwrap() } } }\n"
    'struct Fails { n: i32 }\nimpl Fails { fn new(n: i32) -> Self { if n > 5 { panic!("no"); } Fails { n } } }\n'
    "fn plain() -> Plain { Plain::new(4) }\nfn loud() -> Loud { Loud::new(4) }\nfn list() -> Vec<i32> { vec![4] }\n"
    "fn first<'a>(all: &'a Vec<i32>, _e: i32) -> V<'a> { V { value: &all[0] } }\n"
    "fn inside<'a>(o: &'a Option<i32>, _e: i32) -> V<'a> { V { value: o.as_ref().unwrap() } }\n"
    "fn text<'a>(t: &'a str, _e: i32) -> W<'a> { W { text: t } }\nfn pass<'a>(v: $V<'a>, _e: i32) -> $V<'a> { v }\n"
    "fn later<'a>(_e: i32, v: $V<'a>) -> $V<'a> { v }\nfn put<'a>(to: &mut $V<'a>, v: $V<'a>) { *to = v; }\n"
    "fn check(n: i32) -> Result<i32, i32> { if n > 5 { Err(n) } else { Ok(n) } }\n"
    "fn plain_or(n: i32) -> Result<Plain, i32> { if n > 5 { Err(n) } else { Ok(Plain::new(n)) } }\n"
    "fn loud_or(n: i32) -> Result<Loud, i32> { if n > 5 { Err(n) } else { Ok(Loud::new(n)) } }\n"
    'fn stops(n: i32) -> i32 { if n > 5 { panic!("no"); } n }\nfn num(b: bool) -> i32 { if b { 1 } else { 2 } }\n'
    "macro_rules! early { ($e:expr) => { 'out: { let n = $e; if n > 5 { break 'out 3; } n } } }\n")
# `@` is the place of the branch.
TEMPORARY = {
    "plain": ("Plain(4).view(@)", "Plain::new(4).view(@)"), "destructor": ("Loud(4).view(@)", "Loud::new(4).view(@)"),
    "result": ("plain().view(@)", "plain().view(@)"), "result_destructor": ("loud().view(@)", "loud().view(@)"),
    "text": ('text(std::string("abc").view(), @)', 'text(&String::from("abc"), @)'),
    "list": ("List(4).view(@)", "List::new(4).view(@)"), "list_argument": ("first(list(), @)", "first(&list(), @)"),
    "maybe": ("Maybe(4).view(@)", "Maybe::new(4).view(@)"),
    "optional_argument": ("inside(std::optional<int>(4), @)", "inside(&Some(4 + stops(0)), @)"),
    "chain": ("Plain(4).wrap().view(@)", "Plain::new(4).wrap().view(@)"),
    "chain_own": ("Plain(4).wrap().own(@)", "Plain::new(4).wrap().own(@)")}
# Every expression that branches, leaves the function or can stop the program.
BRANCHES = {
    "none": ("1", "1"), "question": ("?check(1)", "check(1)?"),
    "question_twice": ("?check(1) + ?check(2)", "check(1)? + check(2)?"),
    "question_in_arm": ("(c ? ?check(1) : 2)", "(if c { check(1)? } else { 2 })"),
    "question_in_and": ("num(c && ?check(1) > 0)", "num(c && check(1)? > 0)"),
    "question_in_or": ("num(c || ?check(1) > 0)", "num(c || check(1)? > 0)"),
    "question_in_constructor": ("Fails(?check(1)).n", "Fails::new(check(1)?).n"),
    "question_in_temporary": ("Loud(?check(1)).n", "Loud::new(check(1)?).n"),
    "question_after_comma": ("(yes(), ?check(1))", "{ yes(); check(1)? }"),
    "question_in_macro": ("early!(?check(1))", "early!(check(1)?)"),
    "choice": ("(c ? 1 : 2)", "(if c { 1 } else { 2 })"),
    "choice_of_calls": ("(c ? stops(1) : stops(2))", "(if c { stops(1) } else { stops(2) })"),
    "choice_of_temporaries": ("(c ? Loud(1) : Loud(2)).n", "(if c { Loud::new(1) } else { Loud::new(2) }).n"),
    "and": ("num(c && yes())", "num(c && yes())"), "or": ("num(c || yes())", "num(c || yes())"),
    "panics": ("stops(1)", "stops(1)"), "constructor_panics": ("Fails(1).n", "Fails::new(1).n"),
    "expect": ('check(1).expect("no")', 'check(1).expect("no")'), "divides": ("(8 / k)", "(8 / *k)"),
    "macro": ("early!(1)", "early!(1)"),
    "closure": ("[c]() -> int { if (c) { return 1; } return 2; }()", "(|| { if c { return 1; } 2 })()")}
# What keeps the view: what is there before, the statement with the view `$`, and the read.
KEEPERS = {
    "kept": (("", ""), ("$V<_> h = $;", "let h = $;"), ("seen(h)", "h.seen()")),
    "assigned": (("mut $V<_> h = $N;", "let mut h = $N;"), ("h = $;", "h = $;"), ("seen(h)", "h.seen()")),
    "pushed": (("mut std::vector<$V<_>> out{};", "let mut out = Vec::new();"), ("out.push_back($);", "out.push($);"),
               ("seen(out[0u64])", "out[0].seen()")),
    "field": (("mut Box<_> b = Box<_>($N);", "let mut b = Holder { item: $N };"), ("b.item = $;", "b.item = $;"),
              ("seen(b.item)", "b.item.seen()")),
    "built": (("", ""), ("Box<_> b = Box<_>($);", "let b = Holder { item: $ };"), ("seen(b.item)", "b.item.seen()")),
    "stored": (("mut $V<_> h = $N;", "let mut h = $N;"), ("put(h, $);", "put(&mut h, $);"), ("seen(h)", "h.seen()"))}
# Where the branch stands. `$1` is the expression with `@`, `$0` the one without a branch.
POSITIONS = {
    "after": ("pass($0, @)", "pass($0, @)"), "before": ("later(@, $0)", "later(@, $0)"),
    "outside": ("(c ? $0 : $N)", "(if c { $0 } else { $N })")}
RECEIVERS_BY_BRANCH = {
    "question": ("(?plain_or(4)).view(1)", "plain_or(4)?.view(1)"),
    "question_destructor": ("(?loud_or(4)).view(1)", "loud_or(4)?.view(1)"),
    "choice": ("(c ? Plain(4) : Plain(5)).view(1)", "(if c { Plain::new(4) } else { Plain::new(5) }).view(1)"),
    "choice_destructor": ("(c ? Loud(4) : Loud(5)).view(1)", "(if c { Loud::new(4) } else { Loud::new(5) }).view(1)"),
    "question_argument": ("Plain(?check(4)).view(1)", "Plain::new(check(4)?).view(1)"),
    "question_argument_destructor": ("Loud(?check(4)).view(?check(1))", "Loud::new(check(4)?).view(check(1)?)")}


# `await` is a branch too: a task can end there. Its function can't return an `expected` by `?`.
AWAITS = {"await": ("await one()", "one().await"), "await_in_arm": ("(c ? await one() : 2)", "(if c { one().await } else { 2 })"),
          "await_in_and": ("num(c && await one() > 0)", "num(c && one().await > 0)")}
AWAITING = ("import std.async;\nasync int one() { return 1; }\n",
            "async fn one() -> i32 { 1 }\nfn run_task<F: std::future::Future<Output = i32>>(_f: F) -> i32 { 1 }\n")


def statement_ends() -> tuple[Route, ...]:
    routes, main = [], ("int n = 1;\n  int k = n;", "let n = 1;\n  let k = n;")

    def add(name: str, view: tuple[str, str], keeper: str, is_text: bool, used: tuple[str, str] = ("", "")) -> None:
        if keeper == "returned" and "?" in view[1]:
            return  # GTI-S2045: an `expected` can't carry a view
        kind, waits = "W" if is_text else "V", "_await" in name
        near = ('W<_>("abc")', 'W { text: "abc" }') if is_text else ("V<_>(k)", "V { value: k }")
        view = tuple(part.replace("$N", other) for part, other in zip(view, near))
        for side in ("wrong", "right"):
            texts = []
            for at, seen in ((0, "int m = seen($);"), (1, "let m = $.seen();")):
                value = view[at] if side == "wrong" else near[at]
                inside = "" if side == "wrong" else seen.replace("$", used[at] or view[at])
                if keeper == "returned":
                    give = (f"$V<a> give<lifetime a>(int&<a> k, bool c) {{ {inside} return {value}; }}\n"
                            "expected<int, int> run(int& k, bool c) { $V<_> v = give(k, c); return seen(v); }\n",
                            f"fn give<'a>(k: &'a i32, c: bool) -> $V<'a> {{ {inside} {value} }}\n"
                            "fn run(k: &i32, c: bool) -> Result<i32, i32> { Ok(give(k, c).seen()) }\n")[at]
                else:
                    before, step, read = (part[at] for part in KEEPERS[keeper])
                    body = f"{before} {inside} {step.replace('$V', '#').replace('$N', '%').replace('$', value).replace('#', '$V')}"
                    give = (f"expected<int, int> run(int& k, bool c) {{ {body} return {read}; }}\n",
                            f"fn run(k: &i32, c: bool) -> Result<i32, i32> {{ {body} Ok({read}) }}\n")[at]
                    if waits:  # not `run`: a report could not tell it from `std::async::run`
                        give = AWAITING[at] + (f"async int waits(int& k, bool c) {{ {body} return {read}; }}\n",
                                               f"async fn waits(k: &i32, c: bool) -> i32 {{ {body} {read} }}\n")[at]
                texts.append((STATEMENT[at] + give).replace("$V", kind).replace("$N", near[at]))
            routes.append(declared(f"{name}_{side}", tuple(texts), main,
                                   ("int m = std::async::run(waits(k, true));", "let m = run_task(waits(&k, true));") if waits else
                                   ("int m = run(k, true).value();", "let m = run(&k, true).unwrap();"),
                                   side == "wrong", f"{name}_right", "statement_end"))

    def filled(view: tuple[str, str], branch: str) -> tuple[str, str]:
        return tuple(part.replace("@", inner) for part, inner in zip(view, BRANCHES[branch]))

    for made, view in TEMPORARY.items():
        for branch, form in AWAITS.items():
            for keeper in KEEPERS if made in ("plain", "destructor") else ("kept",):
                add(f"{made}_{branch}_{keeper}", tuple(part.replace("@", one) for part, one in zip(view, form)), keeper, made == "text")
        for branch in BRANCHES:
            for keeper in (*KEEPERS, "returned"):
                # Every pair of the three, not every combination.
                if keeper == "kept" or made in ("plain", "destructor") or branch in ("question", "none"):
                    add(f"{made}_{branch}_{keeper}", filled(view, branch), keeper, made == "text")
        for position, form in POSITIONS.items():
            plain = filled(view, "none")
            if position == "outside" and made != "text":
                continue  # GTI-S2051: `?:` gives no object that borrows
            for branch in ("question", "choice", "panics", "and", "macro") if position != "outside" else ("none",):
                at = tuple(part.replace("$0", one) for part, one in zip(form, plain))
                add(f"{made}_{position}_{branch}", filled(at, branch), "kept", made == "text",
                    # Rust ends the temporaries of an arm with the arm, so its valid program has no arm.
                    plain if position == "outside" else ("", ""))
    for name, view in RECEIVERS_BY_BRANCH.items():
        for keeper in (*KEEPERS, "returned"):
            add(f"receiver_{name}_{keeper}", view, keeper, False)
    return tuple(routes)


# The same with a local of a block. What leaves the block stands between the borrow and its end.
BLOCK_LOCALS = {
    "plain": ("Plain x = Plain(4);", "x.view(1)", "let x = Plain::new(4);", "x.view(1)"),
    "destructor": ("Loud x = Loud(4);", "x.view(1)", "let x = Loud::new(4);", "x.view(1)"),
    "list": ("std::vector<int> x = list();", "first(x, 1)", "let x = list();", "first(&x, 1)"),
    "optional": ("std::optional<int> x = std::optional<int>(4);", "inside(x, 1)", "let x = Some(4 + stops(0));", "inside(&x, 1)"),
    "text": ('std::string x = std::string("abc");', "text(x.view(), 1)", 'let x = String::from("abc");', "text(&x, 1)")}
# `#` borrows from the local, `%` puts back a view that lives. Only the way out decides.
WAYS_OUT = {
    "break": ("for (mut int i = 0; i < 2; ++i) { $L # if (c) { ! break; } % }", "for _ in 0..2 { $L # if c { ! break; } % }"),
    "break_while": ("while (true) { $L # if (c) { ! break; } % }", "loop { $L # if c { ! break; } % }"),
    "break_do": ("do { $L # if (c) { ! break; } % } while (c);", "loop { $L # if c { ! break; } % if !c { break; } }"),
    "break_outer": ("for (mut int i = 0; i < 2; ++i) { $L # while (c) { ! break; } if (c) { ! break; } % }",
                    "for _ in 0..2 { $L # while c { ! break; } if c { ! break; } % }"),
    "break_switch": ("switch (k) { case 1: { $L # if (c) { ! break; } % break; } default: { break; } }",
                     "'out: { match *k { 1 => { $L # if c { ! break 'out; } % } _ => {} } }"),
    "continue": ("for (mut int i = 0; i < 2; ++i) { m = m + seen(h); $L # if (c) { ! continue; } % }",
                 "for _ in 0..2 { m += h.seen(); $L # if c { ! continue; } % }"),
    "continue_while": ("mut int i = 0; while (i < 2) { i = i + 1; m = m + seen(h); $L # if (c) { ! continue; } % }",
                       "let mut i = 0; while i < 2 { i += 1; m += h.seen(); $L # if c { ! continue; } % }"),
    "falls": ("if (c) { $L # ! }", "if c { $L # ! }"), "else": ("if (!c) { m = 2; } else { $L # ! }", "if !c { m = 2; } else { $L # ! }")}
# The same out of a function that got a `mut` reference to the view.
WAYS_BACK = {
    "return": ("$L # if (c) { ! return 1; } % return 2;", "$L # if c { ! return Ok(1); } % Ok(2)"),
    "return_in_loop": ("for (mut int i = 0; i < 2; ++i) { $L # if (c) { ! return 1; } % } return 2;",
                       "for _ in 0..2 { $L # if c { ! return Ok(1); } % } Ok(2)"),
    "question": ("$L # ! int e = ?check(1); % return e;", "$L # ! let e = check(1)?; % Ok(e)"),
    "question_in_arm": ("$L # ! int e = c ? ?check(1) : 2; % return e;", "$L # ! let e = if c { check(1)? } else { 2 }; % Ok(e)"),
    "question_in_loop": ("for (mut int i = 0; i < 2; ++i) { $L # ! int e = ?check(1); % } return 2;",
                         "for _ in 0..2 { $L # ! let _e = check(1)?; % } Ok(2)"),
    "panics": ("$L # ! int e = stops(1); % return e;", "$L # ! let e = stops(1); % Ok(e)"),
    "unexpected": ("$L # if (c) { ! return unexpected(1); } % return 2;", "$L # if c { ! return Err(1); } % Ok(2)")}


def block_ends() -> tuple[Route, ...]:
    routes, main = [], ("int n = 1;\n  int k = n;", "let n = 1;\n  let k = n;")
    for kind, (local, view, rust_local, rust_view) in BLOCK_LOCALS.items():
        name = "W" if kind == "text" else "V"
        near = ('W<_>("abc")', 'W { text: "abc" }') if kind == "text" else ("V<_>(k)", "V { value: k }")
        for way, form in {**WAYS_OUT, **WAYS_BACK}.items():
            back = way in WAYS_BACK
            for side in ("wrong", "right"):
                texts = []
                for at, (declares, borrowed) in enumerate(((local, view), (rust_local, rust_view))):
                    to = "h" if at == 0 or not back else "*h"
                    # A caller's object can't hold the view at all, so the valid program only reads it.
                    keep = f"{to} = {borrowed};" if side == "wrong" or not back else \
                        (f"int s = seen({borrowed});", f"let _s = {borrowed}.seen();")[at]
                    body = form[at].replace("$L", declares).replace("#", keep).replace("%", f"{to} = {near[at]};")
                    # In C and Rust `!` also negates; here it stands alone as a statement.
                    body = body.replace("! ", f"{to} = {near[at]}; " if side == "right" else "")
                    if back:
                        texts.append((f"expected<int, int> leave<lifetime a>(mut $V<a>& h, int&<a> k, bool c) {{ {body} }}\n"
                                      f"int run(int& k, bool c) {{ mut $V<_> h = {near[0]}; auto r = leave(h, k, c); return seen(h); }}\n",
                                      f"fn leave<'a>(h: &mut $V<'a>, k: &'a i32, c: bool) -> Result<i32, i32> {{ {body} }}\n"
                                      f"fn run(k: &i32, c: bool) -> i32 {{ let mut h = {near[1]}; let _r = leave(&mut h, k, c); h.seen() }}\n")[at])
                    else:
                        texts.append((f"int run(int& k, bool c) {{ mut $V<_> h = {near[0]}; mut int m = 0; {body} return m + seen(h); }}\n",
                                      f"fn run(k: &i32, c: bool) -> i32 {{ let mut h = {near[1]}; let mut m = 0; {body} m + h.seen() }}\n")[at])
                routes.append(declared(f"{kind}_{way}_{side}", tuple((a + b).replace("$V", name) for a, b in zip(STATEMENT, texts)), main,
                                       ("int m = run(k, true);", "let m = run(&k, true);"), side == "wrong",
                                       f"{kind}_{way}_right", "block_end"))
    return tuple(routes)


# A task borrows the closure that it runs. The closure is stored with or without its type; what
# happens between the call and `await` decides. A stored closure of Rust is a boxed object whose
# call lends itself to the future.
TASKS = (
    "import std.async;\nimport std.functional;\nimport std.string;\n"
    "int size(std::string& t) { return int(t.size()); }\n",
    "use std::{future::Future, pin::Pin};\ntype Task<'a> = Pin<Box<dyn Future<Output = i32> + 'a>>;\n"
    "trait Reads { fn go<'a>(&'a self) -> Task<'a>; }\nimpl<F: AsyncFn() -> i32> Reads for F { fn go<'a>(&'a self) -> Task<'a> { Box::pin(self()) } }\n"
    "trait Changes { fn go<'a>(&'a mut self) -> Task<'a>; }\n"
    "impl<F: AsyncFnMut() -> i32> Changes for F { fn go<'a>(&'a mut self) -> Task<'a> { Box::pin(self()) } }\n"
    "struct Stored<'b>(Box<dyn Reads + 'b>);\nimpl<'b> Stored<'b> { fn call<'a>(&'a self) -> Task<'a> { self.0.go() } }\n"
    "struct StoredMut<'b>(Box<dyn Changes + 'b>);\nimpl<'b> StoredMut<'b> { fn call<'a>(&'a mut self) -> Task<'a> { self.0.go() } }\n"
    "async fn yield_now() {}\nfn size(t: &String) -> i32 { t.len() as i32 }\n"
    "fn run_task<F: Future<Output = i32>>(_f: F) -> i32 { 3 }\n")
# The closure's own text, a number that it changes, or a text outside that it reads.
TASK_CLOSURES = {
    "owns": ('async [t = std::string("abc")]() -> int { await std::async::yield_now(); return size(t); }',
             '{ let t = String::from("abc"); async move || { yield_now().await; size(&t) } }'),
    "changes": ("async [mut c = 2]() -> int { await std::async::yield_now(); c = c + 1; return c; }",
                "{ let mut c = 2; async move || { yield_now().await; c += 1; c } }"),
    "reads_outside": ("async [&s]() -> int { await std::async::yield_now(); return size(s); }",
                      "async || { yield_now().await; size(&s) }")}
# The declaration of the variable `$V` with the closure `$C`, and a call of it.
TASK_STORAGE = {
    "typed": ("auto $V = $C;", "$V()", "let $V = $C;", "$V()"),
    "erased": ("std::move_only_function<std::task<int>()> $V{$C};", "$V()", "let $V = Stored(Box::new($C));", "$V.call()")}
TASK_STORAGE_MUT = {
    "typed": ("mut auto $V = $C;", "$V()", "let mut $V = $C;", "$V()"),
    "erased": ("mut std::move_only_function<std::task<int>() mut> $V{$C};", "$V()",
               "let mut $V = StoredMut(Box::new($C));", "$V.call()")}
# `$D` declares `f`, `$F` calls it. What stands at `!` happens while the task lives in the wrong
# program, and after it in the right one.
TASK_EVENTS = {
    "moved": ("auto g = std::move(f);", "let _g = f;"),
    "called_again": ("n = n + await $F;", "n += $F.await;"),
    "outside_changed": ('s = std::string("x");', 's = String::from("x");'),
    "outside_moved": ("std::string u = std::move(s); n = n + size(u);", "let u = s; n += size(&u);")}
TASK_STEPS = ("int m = std::async::run(go()) > 0 ? 1 : 0;", "let m = if run_task(go()) > 0 { 1 } else { 0 };")
# GTI's rule in Rust: the future borrows the whole closure. tests/ui/async/lambdas/borrow_conflicts.gti asks for it.
RULED_CLOSURE = "{ let all = (&s, String::new()); async move || { let own = &all; yield_now().await; size(own.0) } }"
TASK_IN_PLACE = (
    ("$D auto task = $F; ! return n + await std::move(task);", "$D let task = $F; ! n + task.await"),
    ("$D auto task = $F; n = n + await std::move(task); ! return n;", "$D let task = $F; n += task.await; ! n"))


def task_borrows() -> tuple[Route, ...]:
    routes, main = [], ("int n = 1;", "let n = 1;")

    def add(name: str, wrong: tuple[str, str], right: tuple[str, str], fine: bool = False) -> None:
        for side, texts in (("together" if fine else "wrong", wrong), ("right", right)):
            routes.append(declared(f"{name}_{side}", tuple(a + b for a, b in zip(TASKS, texts)), main,
                                   TASK_STEPS, side == "wrong", f"{name}_right", "task_borrow"))

    # A task can't be assigned or put into a list, so only a function's result outlives the closure.
    for captured, closure in TASK_CLOSURES.items():
        for stored, form in (TASK_STORAGE_MUT if captured == "changes" else TASK_STORAGE).items():
            if stored == "erased" and captured == "reads_outside":
                continue  # GTI-S2018: a stored closure can't hold a reference
            declares, call = ((form[at].replace("$V", "f").replace("$C", closure[at // 2]) for at in (0, 2)),
                              (form[1].replace("$V", "f"), form[3].replace("$V", "f")))
            declares = tuple(declares)

            def body(text: tuple[str, str], event: tuple[str, str] = ("", "")) -> tuple[str, str]:
                inner = tuple(t.replace("!", e).replace("$D", d).replace("$F", c)
                              for t, e, d, c in zip(text, event, declares, call))
                return (f'async int go() {{ mut std::string s = std::string("abc"); mut int n = size(s); {inner[0]} }}\n',
                        f'async fn go() -> i32 {{ let mut s = String::from("abc"); let mut n = size(&s); {inner[1]} }}\n')
            for event, text in TASK_EVENTS.items():
                if event.startswith("outside") and captured != "reads_outside":
                    continue
                if event == "moved" and captured == "reads_outside":
                    # In Rust's own words the future copies the reference, so the closure may move.
                    direct, right = (tuple(a + b for a, b in zip(TASKS, body(one, text))) for one in TASK_IN_PLACE)
                    ruled = (direct[0], direct[1].replace(closure[1], RULED_CLOSURE))
                    name, steps = f"{stored}_{captured}_moved", TASK_STEPS
                    rule = "a task borrows its closure, also when the closure only holds references"
                    routes.append(replace(
                        declared(f"{name}_wrong", ruled, main, steps, True, f"{name}_right", "task_borrow"),
                        difference=rule, direct=declared(f"{name}_wrong", direct, main, steps, True, f"{name}_right", "task_borrow")))
                    routes.append(declared(f"{name}_right", right, main, steps, False, "", "task_borrow"))
                    continue
                add(f"{stored}_{captured}_{event}", body(TASK_IN_PLACE[0], text), body(TASK_IN_PLACE[1], text),
                    # Two calls may live together if neither changes the closure.
                    fine=event == "called_again" and captured != "changes")
            if captured == "reads_outside":
                continue
            give = (f"std::task<int> give() {{ {declares[0]} return {call[0]}; }}\nasync int go() {{ return await give(); }}\n",
                    f"fn give() -> impl Future<Output = i32> {{ {declares[1]} {call[1]} }}\nasync fn go() -> i32 {{ give().await }}\n")
            owns = (f"async int give() {{ {declares[0]} return await {call[0]}; }}\nasync int go() {{ return await give(); }}\n",
                    f"async fn give() -> i32 {{ {declares[1]} {call[1]}.await }}\nasync fn go() -> i32 {{ give().await }}\n")
            add(f"{stored}_{captured}_returned", give, owns)
            # The same for a closure that the function got by value.
            much, late, early = ("Mut", " mut", "mut ") if captured == "changes" else ("", "", "")
            takes = ((f"<F>({early}F f)", f"<F: AsyncFn{much}() -> i32 + 'static>({early}f: F)") if stored == "typed" else
                     (f"({early}std::move_only_function<std::task<int>(){late}> f)", f"({early}f: Stored{much}<'static>)"))
            go = (f"async int go() {{ {declares[0]} return await give(std::move(f)); }}\n",
                  f"async fn go() -> i32 {{ {declares[1]} give(f).await }}\n")
            add(f"{stored}_{captured}_argument",
                (f"std::task<int> give{takes[0]} {{ return {call[0]}; }}\n{go[0]}",
                 f"fn give{takes[1]} -> impl Future<Output = i32> {{ {call[1]} }}\n{go[1]}"),
                (f"async int give{takes[0]} {{ return await {call[0]}; }}\n{go[0]}",
                 f"async fn give{takes[1]} -> i32 {{ {call[1]}.await }}\n{go[1]}"))
    return tuple(routes)


# An object holds a reference and has storage of its own. What a call returns belongs to one of
# them, and the caller has to know which. The two must not be confused where the stored reference
# came from another reference or from an element.
OWN_BESIDE = (
    "import std.string;\nstruct V<lifetime a> { int&<a> value; V(int&<a> value) : value(value) {} };\nint seen(V& v) { return v.value; }\n"
    "struct Box<lifetime a> { mut V<a> item; Box(V<a> item) : item(item) {} };\nstruct Part { mut int n; Part(int n) : n(n) {} };\n",
    "#[derive(Clone, Copy)]\nstruct V<'a> { value: &'a i32 }\nfn seen(v: &V) -> i32 { *v.value }\nstruct Holder<'a> { item: V<'a> }\nstruct Part { n: i32 }\n")
# The declarations with the accessor at `$M` or behind them, the type, an object of `$A`, its own
# part, its stored reference, and a change of the own part.
OWNERS_BESIDE = {
    "number": (("class K<lifetime a> { public: int&<a> item; mut int own = 4; K(int&<a> item) : item(item) {} $M };\n",
                "struct K<'a> { item: &'a i32, own: i32 }\nimpl<'a> K<'a> { fn new(item: &'a i32) -> Self { K { item, own: 4 } } $M }\n"),
               "K", ("K<_>($A)", "K::new($A)"), "own", "item", ("k.own = 5;", "k.own = 5;")),
    "list": (("class K<lifetime a> { public: int&<a> item; mut std::vector<int> own{}; K(int&<a> item) : item(item) { this.own.push_back(4); } $M };\n",
              "struct K<'a> { item: &'a i32, own: Vec<i32> }\nimpl<'a> K<'a> { fn new(item: &'a i32) -> Self { K { item, own: vec![4] } } $M }\n"),
             "K", ("K<_>($A)", "K::new($A)"), "own[0u64]", "item", ("k.own.push_back(5);", "k.own.push(5);")),
    "nested": (("class In<lifetime a> { public: int&<a> item; mut int own = 4; In(int&<a> item) : item(item) {} };\n"
                "class K<lifetime a> { public: mut In<a> in; K(int&<a> item) : in(In<_>(item)) {} $M };\n",
                "struct In<'a> { item: &'a i32, own: i32 }\nstruct K<'a> { inner: In<'a> }\n"
                "impl<'a> K<'a> { fn new(item: &'a i32) -> Self { K { inner: In { item, own: 4 } } } $M }\n"),
               "K", ("K<_>($A)", "K::new($A)"), "in.own", "in.item", ("k.in.own = 5;", "k.inner.own = 5;")),
    "base": (("class In<lifetime a> { public: int&<a> item; mut int own = 4; In(int&<a> item) : item(item) {} };\n"
              "class K<lifetime a> : public In<a> { public: K(int&<a> item) : In<a>(item) {} $M };\n",
              "struct In<'a> { item: &'a i32, own: i32 }\nstruct K<'a> { inner: In<'a> }\n"
              "impl<'a> K<'a> { fn new(item: &'a i32) -> Self { K { inner: In { item, own: 4 } } } $M }\n"),
             "K", ("K<_>($A)", "K::new($A)"), "own", "item", ("k.own = 5;", "k.inner.own = 5;")),
    "payload": (("class In<lifetime a> { public: int&<a> item; mut int own = 4; In(int&<a> item) : item(item) {} };\n"
                 "enum class K<lifetime a> { one(In<a> x), two(In<a> x) };\n",
                 "struct In<'a> { item: &'a i32, own: i32 }\nenum K<'a> { One(In<'a>), Two(In<'a>) }\n"),
                "K", ("K<_>::one(In<_>($A))", "K::One(In { item: $A, own: 4 })"), "own", "item",
                ("k = K<_>::two(In<_>(q));", "k = K::Two(In { item: &q, own: 4 });"))}
# What the call returns, and which lifetime the signature gives it.
ACCESSES_BESIDE = {"own": ("own", ""), "own_written": ("own", "k"), "own_method": ("own", "method"), "either": ("either", ""),
                   "either_written": ("either", "k"), "stored": ("stored", ""), "stored_written": ("stored", "a"),
                   "stored_method": ("stored", "method")}
# The statements before, the reference, and a change of what it refers to.
MADE_BESIDE = {
    "element": (("mut std::vector<int> x{}; x.push_back(1);", "let mut x = vec![1];"), ("x[0u64]", "&x[0]"), ("x.push_back(7);", "x.push(7);")),
    "local": (("mut int x = 1;", "let mut x = 1;"), ("x", "&x"), ("x = 7;", "x = 7;")),
    "reference": (("mut int y = 1; int& x = y;", "let mut y = 1; let x = &y;"), ("x", "x"), ("y = 7;", "y = 7;")),
    "field": (("mut Part x{1};", "let mut x = Part { n: 1 };"), ("x.n", "&x.n"), ("x.n = 7;", "x.n = 7;")),
    "parameter": (("", ""), ("p", "&*p"), ("p = 7;", "*p = 7;"))}
KEPT_BESIDE = {
    "pushed": (("mut std::vector<V<_>> h{};", "let mut h = Vec::new();"), ("h.push_back($);", "h.push($);"), ("seen(h[0u64])", "seen(&h[0])")),
    "assigned": (("mut V<_> h = V<_>(q);", "let mut h = V { value: &q };"), ("h = $;", "h = $;"), ("seen(h)", "seen(&h)")),
    "field": (("mut Box<_> h = Box<_>(V<_>(q));", "let mut h = Holder { item: V { value: &q } };"), ("h.item = $;", "h.item = $;"),
              ("seen(h.item)", "seen(&h.item)"))}
EVENTS_BESIDE = ("ended", "moved", "changed")


def own_beside_reference() -> tuple[Route, ...]:
    routes = []
    dimensions = (OWNERS_BESIDE, ACCESSES_BESIDE, MADE_BESIDE, KEPT_BESIDE, EVENTS_BESIDE)
    first = tuple(next(iter(values)) for values in dimensions)
    for chosen in product(*dimensions):
        # All pairs of the choices, and all triples of access, origin and event.
        if sum(a != b for a, b in zip(chosen, first)) > 2 and (chosen[0], chosen[3]) != (first[0], first[3]):
            continue
        owner, access, origin, keeper, event = chosen
        declares, kind, make, own, stored, change = OWNERS_BESIDE[owner]
        returns, written = ACCESSES_BESIDE[access]
        if owner == "payload" and written == "method":
            continue
        made, reference, other = MADE_BESIDE[origin]
        texts = []
        for at in (0, 1):
            inner = "" if owner == "payload" or at == 0 or owner not in ("nested", "base") else "inner."
            parts = [part if at == 0 else inner + part.replace("in.", "").replace("0u64", "0") for part in (own, stored)]

            def value(of: str, part: int) -> str:
                return f"{of}.{parts[part]}" if at == 0 or part else f"&{of}.{parts[part]}"

            def body(of: str) -> str:
                a, b = value(of, 0), value(of, 1)
                if returns == "either":
                    return (f"if (yes()) {{ return {a}; }} return {b};", f"if yes() {{ return {a}; }} {b}")[at]
                return (f"return {(a, b)[returns == 'stored']};", (a, b)[returns == "stored"])[at]
            inside = (body("k"), body("k"))[at]
            if owner == "payload":
                inside = (f"switch (k) {{ case K::one(auto& x): {{ {body('x')} }} case K::two(auto& x): {{ {body('x')} }} }}",
                          f"match k {{ K::One(x) => {{ {body('x')} }} K::Two(x) => {{ {body('x')} }} }}")[at]
            method, function = "", ""
            if written == "method":
                method = (f"int& get() {{ {body('this')} }}", f"fn get(&self) -> &i32 {{ {body('self')} }}")[at]
            else:
                function = {"": ("int& get(K& k)", "fn get<'k, 'a>(k: &'k K<'a>) -> &'k i32"),
                            "k": ("int&<k> get<lifetime k, lifetime a>(K<a>&<k> k)", "fn get<'k, 'a>(k: &'k K<'a>) -> &'k i32"),
                            "a": ("int&<a> get<lifetime k, lifetime a>(K<a>&<k> k)", "fn get<'k, 'a>(k: &'k K<'a>) -> &'a i32")}[written][at] \
                    + f" {{ {inside} }}\n"
            call = "k.get()" if method else ("get(k)", "get(&k)")[at]
            before, keep, read = (part[at] for part in KEPT_BESIDE[keeper])
            keep = keep.replace("$", (f"V<_>({call})", f"V {{ value: {call} }}")[at])
            obj = (f"mut K<_> k = {make[0]};", f"let mut k = {make[1]};")[at].replace("$A", reference[at])
            opens, closes = ("{ ", " }") if event == "ended" else ("", "")
            happens = {"ended": "", "moved": ("K<_> moved = std::move(k);", "let moved = k;")[at], "changed": change[at]}[event]
            use = (f"m = m + {read};", f"m += {read};")[at]
            sides = {"wrong": f"{opens}{obj} {keep} {happens}{closes} {use}", "right": f"{opens}{obj} {keep} {use} {happens}{closes}"}
            if written == "a":  # the object may go; only what it refers to counts
                sides = {"wrong": f"{opens}{obj} {keep}{closes} {other[at]} {use}", "right": f"{opens}{obj} {keep} {happens}{closes} {use}"}
            start = (f"{made[at]} int q = 1; mut int m = 0; {before}", f"{made[at]} let q = 1; let mut m = 0; {before}")[at]
            texts.append({side: OWN_BESIDE[at] + declares[at].replace("$M", method) + function
                          + (f"int run(mut int& p) {{ {start} {text} return m; }}\n", f"fn run(p: &mut i32) -> i32 {{ {start} {text} m }}\n")[at]
                          for side, text in sides.items()})
        name = f"{owner}_{access}_{origin}_{keeper}_{event}"
        for side in ("wrong", "right"):
            routes.append(declared(f"{name}_{side}", (texts[0][side], texts[1][side]), ("mut int n = 1;", "let mut n = 1;"),
                                   ("int r = run(n);", "let r = run(&mut n);"), side == "wrong", f"{name}_right", "own_beside"))
    return tuple(routes)


OWN_BESIDE_REFERENCE = Group(
    "What a call returns from an object that also holds a reference belongs to the object or to what the reference "
    "refers to. Rust writes the base class as a field.",
    (Shape("own_beside", own_beside_reference()),))


# A constructor stores a reference whose lifetime is not that of the object. Its body, an
# initializer, a base or a method that it calls does so. The base classes, the member, what the
# constructor does with `$X`, and how a user reads the reference.
CONSTRUCTOR_STORES = {
    "init": (("", ""), ("int&$A item;", "item: &'a i32"), (" : item($X)", "", ""), ("K { item: $X$T }", "", ""), (".item", ".item")),
    "nested": (("", ""), ("mut V$A item;", "item: V<'a>"), (" : item(V$A($X))", "", ""), ("K { item: V { value: $X }$T }", "", ""),
               (".item.value", ".item.value")),
    "base": (("class B$L { public: int&$A item; B(int&$A x) : item(x) {} };\n", "struct B<'a> { item: &'a i32 }\n"),
             ("", "inner: B<'a>"), (" : B$A($X)", "", ""), ("K { inner: B { item: $X }$T }", "", ""), (".item", ".inner.item")),
    "push": (("", ""), ("mut std::vector<V$A> item{};", "item: Vec<V<'a>>"), ("", "this.item.push_back(V$A($X));", ""),
             ("K { item: Vec::new()$T }", "me.item.push(V { value: $X });", ""), (".item[0u64].value", ".item[0].value")),
    "method": (("", ""), ("mut std::vector<V$A> item{};", "item: Vec<V<'a>>"),
               ("", "this.put($X);", "void put(int&$A x) mut { this.item.push_back(V$A(x)); }"),
               ("K { item: Vec::new()$T }", "me.put($X);", "fn put(&mut self, x: &'a i32) { self.item.push(V { value: x }); }"),
               (".item[0u64].value", ".item[0].value"))}
# Is the object's lifetime without a name, with one, or also written at another parameter?
CONSTRUCTOR_SLOTS = {"unnamed": ("unwritten", "own"), "named": ("unwritten", "same", "own", "related"),
                     "written": ("unwritten", "same", "own", "related")}


def constructor_lifetimes() -> tuple[Route, ...]:
    routes = []
    for (way, (bases, member, gti, rust, reads)), slot in product(CONSTRUCTOR_STORES.items(), CONSTRUCTOR_SLOTS):
        for given in CONSTRUCTOR_SLOTS[slot]:
            if way == "method" and slot == "unnamed":
                continue  # the method's own need would be a second question
            # LC-7: what is unwritten is inferred where the slot is unwritten too, and Rust writes it out.
            fails = given == "own" and slot != "unnamed" or given == "unwritten" and slot == "written"
            both, name = slot == "written", f"{way}_{slot}_{given}"
            head, arg = ("<lifetime a>", "<a>") if slot != "unnamed" else ("", "")

            def names(text: str) -> str:
                return (text.replace("$L", head).replace("$A", arg).replace("$X", "x")
                        .replace("$T", ", two: k" if both else ""))
            own = "<lifetime b>" if given in ("own", "related") else ""
            x = {"unwritten": "int& x", "same": "int&<a> x", "own": "int&<b> x", "related": "int&<b> x"}[given]
            bound = " requires outlives<b, a>" if given == "related" else ""
            starts, does, more = map(names, gti)
            if both:
                starts = f"{starts}, two(k)" if starts else " : two(k)"
            lives = {"related": ("'b ", "<'b>", " where 'b: 'a"), "own": ("'b ", "<'b>", "")}.get(given) if fails or bound else None
            lives = lives or ("" if fails else "'a ", "", "")
            derives = f" : public B{arg}" if way == "base" else ""
            texts = [
                f"class V{head} {{ public: int&{arg} value; V(int&{arg} value) : value(value) {{}} }};\n{names(bases[0])}"
                f"class K{head}{derives} {{\npublic:\n  {names(member[0])}{' int&<a> two;' if both else ''}\n"
                f"  K{own}({'int&<a> k, ' if both else ''}{x}){bound}{starts} {{ {does} }}\n  {more}\n}};\n",
                "#[derive(Clone, Copy)]\nstruct V<'a> { value: &'a i32 }\n" + bases[1]
                + f"struct K<'a> {{ {member[1]}{', two: &%sa i32' % chr(39) if both else ''} }}\nimpl<'a> K<'a> {{\n"
                f"  fn new{lives[1]}({'k: &%sa i32, ' % chr(39) if both else ''}x: &"
                + lives[0]
                + f"i32) -> Self{lives[2]} {{ let mut me = {names(rust[0])}; {names(rust[1])} me }}\n  {rust[2]}\n}}\n"]
            kind = "K<_>" if arg else "K"
            made = (f"{kind} built = {kind}({'q, ' if both else ''}n);", f"let built = K::new({'&q, ' if both else ''}&n);")
            use, change = ("m = built%s;" % reads[0], "m = *built%s;" % reads[1]), ("n = 5;", "n = 5;")
            start = ("int q = 1; mut int m = 0; mut int n = 1;", "let q = 1; let mut m = 0; let mut n = 1;")

            def add(caller: str, side: str, steps: tuple[str, str], beside: tuple[str, str] = ("", ""), twin: str = "") -> None:
                routes.append(declared(f"{name}_{caller}_{side}", (texts[0] + beside[0], texts[1] + beside[1]), start, steps,
                                       side == "wrong", twin, "constructor_lifetime"))
            right = tuple(f"{a} {b} {c}" for a, b, c in zip(made, use, change))
            if fails:
                valid = f"{way}_{slot}_{'same' if slot != 'unnamed' else 'unwritten'}"
                add("uncalled", "wrong", ("m = 1;", "m = 1;"), twin=f"{valid}_uncalled_right")
                add("called", "wrong", right, twin=f"{valid}_called_right")
                continue
            add("uncalled", "right", ("m = 1;", "m = 1;"))
            add("called", "right", right)
            add("called", "wrong", tuple(f"{a} {c} {b}" for a, b, c in zip(made, use, change)), twin=f"{name}_called_right")
            if arg:
                for side, used in (("right", "k"), ("wrong", "x")):
                    add("relayed", side, ("m = 1;", "m = 1;"), (
                        f"K<a> relay<lifetime a, lifetime b>(int&<a> k, int&<b> x) {{ return K<a>({'k, ' if both else ''}{used}); }}\n",
                        f"fn relay<'a, 'b>(k: &'a i32, x: &'b i32) -> K<'a> {{ K::new({'k, ' if both else ''}{used}) }}\n"),
                        f"{name}_relayed_right" if side == "wrong" else "")
    return tuple(routes)


CONSTRUCTOR_LIFETIMES = Group(
    "A constructor's need belongs to its contract only where GTI infers it. A written lifetime that the signature does "
    "not relate to the object's is an error in the constructor, called or not. Rust has no unwritten relation: it needs the "
    "lifetime that GTI infers (LC-7), so the Rust program writes it. Rust writes the base class as a field.",
    (Shape("constructor_lifetime", constructor_lifetimes()),))


# Storage that lives as long as the program or its thread, and that every function can change. Rust
# passes it as `s: &mut State`. The struct, the declaration and the place `$P` in GTI.
STATE_CLASS = ("struct State {{\n  mut int n = 1;\n{}  State() = default;\n  int& look() {{ return this.n; }}\n"
               "  mut int& slot() mut {{ return this.n; }}\n  void set() mut {{ this.n = 6; }}\n}};\n")
LARGE = STATE_CLASS.format('  mut std::vector<int> list{};\n  mut std::string text = std::string("a");\n')
STATE_KINDS = {
    "global": (LARGE, "mut State state = State();\n", "state"),
    "field": (LARGE, "class Home {\npublic:\n  static mut State at = State();\n};\n", "Home::at"),
    "thread": (LARGE, "thread_local mut State state{};\n", "state"),
    # GTI-S2061: a `static` local can't have a type that needs cleanup.
    "local": (STATE_CLASS.format(""), "mut State& state() { static mut State s{}; return s; }\n", "state()"),
    "local_thread": (LARGE, "mut State& state() { thread_local mut State s{}; return s; }\n", "state()")}
STATE_RUST = (
    "struct State { n: i32, list: Vec<i32>, text: String }\nimpl State {\n"
    "  fn new() -> Self { State { n: 1, list: vec![], text: String::from(\"a\") } }\n  fn look(&self) -> &i32 { &self.n }\n"
    "  fn slot(&mut self) -> &mut i32 { &mut self.n }\n  fn set(&mut self) { self.n = 6; }\n}\n"
    "#[derive(Clone, Copy)]\nstruct V<'a> { value: &'a i32 }\nfn seen(v: &V) -> i32 { *v.value }\n")
# A function can return only a whole global in GTI (GTI-S2017 for a field), so `returned` has one part.
# What is borrowed, also for a change, and what ends the borrow.
STATE_PARTS = {
    "number": (("$P.n", "&s.n"), ("$P.n", "&mut s.n"), ("$P.n = 6;", "s.n = 6;")),
    "method": (("$P.look()", "s.look()"), ("$P.slot()", "s.slot()"), ("$P.set();", "s.set();")),
    "element": (("$P.list[0u64]", "&s.list[0]"), ("$P.list[0u64]", "&mut s.list[0]"), ("$P.list.push_back(6);", "s.list.push(6);")),
    "replaced": (("$P.list[0u64]", "&s.list[0]"), ("$P.list[0u64]", "&mut s.list[0]"), ("$P = State();", "*s = State::new();")),
    "text": (("$P.text.view()", "s.text.as_str()"), None, ('$P.text = std::string("b");', 's.text = String::from("b");'))}
# How the borrow is kept in `run`, and its use.
STATE_KEPT = {
    "reference": ("int& r = $;", "let r = $;", "m = m + r;", "m += *r;"),
    "exclusive": ("mut int& r = $;", "let r = $;", "r = 3;", "*r = 3;"),
    "object": ("V<_> v = V<_>($);", "let v = V { value: $ };", "m = m + seen(v);", "m += seen(&v);"),
    "list": ("mut std::vector<V<_>> h{}; h.push_back(V<_>($));", "let mut h = vec![]; h.push(V { value: $ });",
             "m = m + seen(h[0u64]);", "m += seen(&h[0]);"),
    "returned": ("State& r = give();", "let r = give(s);", "m = m + r.n;", "m += r.n;")}
NATIVE = "using Hook = () -> void;\n"
NATIVE_RUST = (
    "use std::sync::Mutex;\nstatic KEPT: Mutex<Option<fn(&mut State)>> = Mutex::new(None);\n"
    "fn keep(f: fn(&mut State)) { *KEPT.lock().unwrap() = Some(f); }\n"
    "fn trigger(s: &mut State) { let kept = *KEPT.lock().unwrap(); if let Some(f) = kept { f(s) } }\n")
# Who changes the storage: what is declared around `$W`, and what stands in `run`.
STATE_EVENTS = {
    "function": ("void touch() { $W }\n", "fn touch(s: &mut State) { $W }\n", "touch();", "touch(s);"),
    "direct": ("", "", "$W", "$W"),
    "callee": ("void inner() { $W }\nvoid touch() { inner(); }\n",
               "fn inner(s: &mut State) { $W }\nfn touch(s: &mut State) { inner(s); }\n", "touch();", "touch(s);"),
    "closure": ("", "", "auto act = []() { $W }; act();", "let act = |s: &mut State| { $W }; act(s);"),
    "destructor": ("class Guard {\npublic:\n  Guard() = default;\n  ~Guard() { $W }\n};\n",
                   "struct Guard<'s> { s: &'s mut State }\nimpl Drop for Guard<'_> { fn drop(&mut self) { let s = &mut *self.s; $W } }\n",
                   "{ Guard guard{}; }", "{ let _guard = Guard { s: &mut *s }; }"),
    "interface": ("interface Action { void act(); };\nclass Setter : public Action {\npublic:\n  Setter() = default;\n  void act() override { $W }\n};\n",
                  "trait Action { fn act(&self, s: &mut State); }\nstruct Setter;\nimpl Action for Setter { fn act(&self, s: &mut State) { $W } }\n",
                  "Setter setter{}; Action& action = setter; action.act();", "let action: &dyn Action = &Setter; action.act(s);"),
    "read": ("int peek() { return $P.n; }\n", "fn peek(s: &State) -> i32 { s.n }\n", "m = m + peek();", "m += peek(s);"),
    # C calls a GTI function, or GTI calls one through a native callback value. The last two texts stand before the borrow.
    "native_kept": (NATIVE + 'extern "C" { void keep_callback(Hook f); void trigger(); }\nvoid touch() { $W }\n',
                    NATIVE_RUST + "fn touch(s: &mut State) { $W }\n", "trigger();", "trigger(s);",
                    "unsafe { keep_callback(touch); }", "keep(touch);"),
    "native_variable": (NATIVE + 'extern "C" { mut Hook hook; void trigger(); }\nvoid touch() { $W }\n',
                        NATIVE_RUST + "fn touch(s: &mut State) { $W }\n", "trigger();", "trigger(s);",
                        "unsafe { hook = touch; }", "keep(touch);"),
    "native_argument": (NATIVE + 'extern "C" { void now(Hook f); }\nvoid touch() { $W }\n',
                        "fn now(s: &mut State, f: fn(&mut State)) { f(s) }\nfn touch(s: &mut State) { $W }\n",
                        "unsafe { now(touch); }", "now(s, touch);"),
    "native_value": (NATIVE + "void touch() { $W }\n", "fn touch(s: &mut State) { $W }\n", "unsafe { hook(); }", "hook(s);",
                     "Hook hook = touch;", "let hook: fn(&mut State) = touch;"),
    "native_returned": (NATIVE + 'extern "C" { void keep_callback(Hook f); Hook kept(); }\nvoid touch() { $W }\n',
                        NATIVE_RUST + "fn touch(s: &mut State) { $W }\n", "unsafe { Hook hook = kept(); hook(); }", "trigger(s);",
                        "unsafe { keep_callback(touch); }", "keep(touch);"),
    # Valid: the callback changes another global, or C never gets a function.
    "native_other": (NATIVE + 'extern "C" { void keep_callback(Hook f); void trigger(); }\nmut int apart = 0;\nvoid touch() { apart = 6; }\n',
                     "use std::sync::Mutex;\nstatic KEPT: Mutex<Option<fn(&mut i32)>> = Mutex::new(None);\n"
                     "fn keep(f: fn(&mut i32)) { *KEPT.lock().unwrap() = Some(f); }\n"
                     "fn trigger(s: &mut i32) { let kept = *KEPT.lock().unwrap(); if let Some(f) = kept { f(s) } }\n"
                     "fn touch(s: &mut i32) { *s = 6; }\n", "trigger();", "trigger(&mut apart);",
                     "unsafe { keep_callback(touch); }", "let mut apart = 0; keep(touch);"),
    "native_quiet": ('extern "C" { void trigger(); }\n', "fn trigger() {}\n", "trigger();", "trigger();")}
STATE_HARMLESS = ("native_other", "native_quiet")


def static_storage() -> tuple[Route, ...]:
    routes = []
    dimensions = (STATE_KINDS, STATE_PARTS, STATE_KEPT, STATE_EVENTS)
    first = tuple(next(iter(values)) for values in dimensions)

    def add(name: str, texts: tuple[str, str], wrong: bool, twin: str) -> None:
        routes.append(declared(name, texts, ("mut int n = 1;", "let mut n = 1; let mut state = State::new();"),
                               ("int r = run();", "let r = run(&mut state);"), wrong, twin, "static_storage"))
    for chosen in product(*dimensions):
        kind, part, keeper, event = chosen
        if sum(a != b for a, b in zip(chosen, first)) > 2 or kind == "local" and part in ("element", "replaced", "text") \
                or part == "text" and keeper != "reference" or keeper == "returned" and (part != "number" or kind.startswith("local")):
            continue
        large, declares, place = STATE_KINDS[kind]
        shared, changing, write = STATE_PARTS[part]
        reference = changing if keeper == "exclusive" else shared
        texts = []
        for at in (0, 1):
            take, use = STATE_KEPT[keeper][at], STATE_KEPT[keeper][at + 2]
            if part == "text":
                take, use = (("std::string_view r = $;", "let r = $;")[at], ("m = m + int(r.size());", "m += r.len() as i32;")[at])
            around, happens = STATE_EVENTS[event][at], STATE_EVENTS[event][at + 2]
            before = "".join(f"{text} " for text in STATE_EVENTS[event][at + 4:at + 5])
            helper = ("State& give() { return $P; }\n", "fn give(s: &State) -> &State { s }\n")[at] if keeper == "returned" else ""
            fill = ("$P.list.push_back(1); ", "s.list.push(1); ")[at] if part in ("element", "replaced") else ""
            sides = {"wrong": f"{take} {happens} {use}", "right": f"{take} {use} {happens}"}
            texts.append({side: ("".join((
                (large + "struct V<lifetime a> { int&<a> value; V(int&<a> value) : value(value) {} };\nint seen(V& v) { return v.value; }\n" + declares,
                 STATE_RUST)[at], helper, around,
                ("int run() { mut int m = 0; ", "fn run(s: &mut State) -> i32 { let mut m = 0; ")[at], fill, before, body,
                (" return m; }\n", " m }\n")[at]))).replace("$W", write[at]).replace("$P", place).replace("$", reference[at].replace("$P", place))
                for side, body in sides.items()})
        name = f"{kind}_{part}_{keeper}_{event}"
        together = event in STATE_HARMLESS or event == "read" and keeper != "exclusive"
        for side in ("wrong", "right"):
            add(f"{name}_{'together' if together and side == 'wrong' else side}", (texts[0][side], texts[1][side]),
                side == "wrong" and not together, "" if side == "right" or together else f"{name}_right")
    # A function that got the borrow as an argument changes the storage itself.
    for kind, (large, declares, place) in STATE_KINDS.items():
        for side, given in (("wrong", (f"late({place}.n)", "late(&s.n, s)")), ("right", (f"late(1 + {place}.n)", "{ let k = 1 + s.n; late(&k, s) }"))):
            add(f"{kind}_argument_{side}", (
                f"{large}{declares}int late(int& x) {{ {place}.n = 6; return x; }}\nint run() {{ return {given[0]}; }}\n",
                f"{STATE_RUST}fn late(x: &i32, s: &mut State) -> i32 {{ s.n = 6; *x }}\nfn run(s: &mut State) -> i32 {{ {given[1]} }}\n"),
                side == "wrong", f"{kind}_argument_right" if side == "wrong" else "")
    # A function borrows its own storage and is called again meanwhile.
    for kind, word in (("static", "static"), ("thread", "thread_local")):
        for side, body in (("wrong", ("int& r = n; go(false); return r;", "let r = &s.n; go(s, false); *r")),
                           ("right", ("int& r = n; int k = r; go(false); return k;", "let r = &s.n; let k = *r; go(s, false); k"))):
            add(f"recursion_{kind}_{side}", (
                f"int go(bool again) {{ {word} mut int n = 1; if (!again) {{ n = 6; return 0; }} {body[0].replace("go(f", "[[discard]] go(f")} }}\nint run() {{ return go(true); }}\n",
                f"{STATE_RUST}fn go(s: &mut State, again: bool) -> i32 {{ if !again {{ s.n = 6; return 0; }} {body[1]} }}\n"
                "fn run(s: &mut State) -> i32 { go(s, true) }\n"), side == "wrong", f"recursion_{kind}_right" if side == "wrong" else "")
    return tuple(routes)


STATIC_STORAGE = Group(
    "A mutable global, static field, `static` local or `thread_local` variable is like a hidden `mut` parameter of each function "
    "that uses it. Safe Rust has none of them, so its program passes the storage as `&mut State` through the same functions.",
    (Shape("static_storage", static_storage(), approximate="the storage is a parameter, which a GTI signature does not show"),))


# Who writes the state where the program shows no call, or a call that is hard to see: the declarations
# beside `State`, what stands before the borrow, and what writes. `state.n = 6` is the write unless noted.
def counting_allocator(allocate: str, release: str) -> str:
    return ("import std.memory;\nimport std.resource;\nimport std.resource_vector;\n"
            "class Counts {\n  std::process_resource process{};\npublic:\n  Counts() = default;\n"
            "  unsafe expected<std::raw_allocation, std::alloc_errc> allocate(std::layout request) { "
            f"{allocate}unsafe {{ return this.process.allocate(request); }} }}\n"
            f"  unsafe void release(std::raw_allocation allocation) {{ {release}unsafe {{ this.process.release(allocation); }} }}\n}};\n")


RUST_WRITE = "fn touch(s: &mut State) { s.n = 6; }\n"
RUST_DROP = ("struct Ends<'s> { s: &'s mut State }\nimpl Drop for Ends<'_> { fn drop(&mut self) { self.s.n = 6; } }\n",
             "drop(Ends { s: &mut *s });")
WRITING_DESTRUCTOR = "class Ends {\npublic:\n  Ends() = default;\n  Ends(Ends&& other) = default;\n  ~Ends() { state.n = 6; }\n};\n"
WRITING_CLASS = "class Num {\npublic:\n  mut int n = 1;\n  Num() = default;\n  %s\n};\n"
OWN_ALLOCATOR = "Counts counts{}; auto bound = unsafe { std::bind_resource(counts) }; mut std::resource_vector<int, Counts> own{bound};"
WRITERS = {
    # The program's own allocator counts in a global.
    "allocation": (counting_allocator("state.n = 6; ", ""), OWN_ALLOCATOR, "own.push_back(1);"),
    "reallocation": (counting_allocator("state.n = 6; ", ""), OWN_ALLOCATOR + " own.push_back(1);", "own.reserve(99u64);"),
    "release": (counting_allocator("", "state.n = 6; "), OWN_ALLOCATOR + " own.push_back(1);", "own.release();"),
    "release_at_end": (counting_allocator("", "state.n = 6; "), "", "{ " + OWN_ALLOCATOR + " own.push_back(1); }"),
    # A destructor that no word in `run` names.
    "destructor_of_field": (WRITING_DESTRUCTOR + "class Has {\npublic:\n  Ends ends;\n  Has() = default;\n};\n", "", "{ Has has{}; }"),
    "destructor_of_element": (WRITING_DESTRUCTOR, "mut std::vector<Ends> own{}; own.push_back(Ends());", "own.clear();"),
    "destructor_of_temporary": (WRITING_DESTRUCTOR, "", "[[discard]] Ends();"),
    "destructor_of_old_value": (WRITING_DESTRUCTOR, "mut Ends ends{}; mut Ends other{};", "ends = std::move(other);"),
    # Calls that are written as something else.
    "assignment": (WRITING_CLASS % "void operator=(Num& other) mut { state.n = 6; this.n = other.n; }", "mut Num x{}; Num y{};", "x = y;"),
    "addition": (WRITING_CLASS % "void operator+=(int by) mut { state.n = 6; this.n += by; }", "mut Num x{};", "x += 1;"),
    "conversion": (WRITING_CLASS % "implicit operator int64_t() { state.n = 6; return 1; }", "Num x{};", "int64_t t = x;"),
    "truth": (WRITING_CLASS % "operator bool() { state.n = 6; return true; }", "Num x{};", "if (x) { m = m + 1; }"),
    "comparison": (WRITING_CLASS % "bool operator==(Num& other) { state.n = 6; return true; } bool operator!=(Num& other) { state.n = 6; return false; }", "Num x{}; Num y{};", "if (x != y) { m = m + 1; }"),
    "subscript": (WRITING_CLASS % "int& operator[](int at) { state.n = 6; return this.n; }", "Num x{};", "m = m + x[0];"),
    "implicit_constructor": (WRITING_CLASS % "implicit Num(int n) : n(n) { state.n = 6; }", "", "Num y = 2;"),
    "field_initializer": ("int next() { state.n = 6; return 1; }\nclass Num {\npublic:\n  int n = next();\n  Num() = default;\n};\n", "", "Num y{};"),
    "default_argument": ("int next() { state.n = 6; return 1; }\nint plus(int a, int b = next()) { return a + b; }\n", "", "m = m + plus(1);"),
    "loop_cursor": ("class End { public: End() = default; };\nclass At {\n  mut int n = 0;\npublic:\n  At() = default;\n  int& operator*() { return this.n; }\n"
                    "  void operator++() mut { state.n = 6; this.n += 1; }\n  bool operator!=(End& other) { return this.n < 2; }\n};\n"
                    "class Steps {\npublic:\n  Steps() = default;\n  At begin() { return At(); }\n  End end() { return End(); }\n};\n",
                    "Steps steps{};", "for (auto& k : steps) { m = m + k; }"),
    # The body is known only through a type argument, or is chosen by the library.
    "generic_function": ("class Act {\npublic:\n  Act() = default;\n  void run() { state.n = 6; }\n};\n"
                         "concept Runs<F> = requires(F& f) { { f.run() } -> void; };\nvoid act<Runs F>(F& f) { f.run(); }\n", "Act a{};", "act(a);"),
    "generic_closure": ("concept Runs<F> = requires(F& f) { { f() } -> void; };\nvoid act<Runs F>(F& f) { f(); }\n", "auto run_it = []() -> void { state.n = 6; };", "act(run_it);"),
    "generic_class": ("interface Action { void act(); };\nclass Setter<T> : public Action {\npublic:\n  Setter() = default;\n  void act() override { state.n = 6; }\n};\n"
                      "void through(Action& a) { a.act(); }\n", "Setter<int> setter{};", "through(setter);"),
    "library_sort": ("import std.algorithm;\n", "mut std::vector<int> own{}; own.push_back(2); own.push_back(1);",
                     "std::sort(own, [](int& a, int& b) -> bool { state.n = 6; return a < b; });"),
    "library_compares": (WRITING_CLASS % "bool operator==(Num& other) { state.n = 6; return true; } bool operator!=(Num& other) { return false; }", "mut std::vector<Num> own{}; own.push_back(Num());",
                         "if (own.contains(Num())) { m = m + 1; }"),
    # Values that hold a function.
    "function_pointer": ("import std.functional;\nvoid touch() { state.n = 6; }\n", "std::function_ptr<void()> f{touch};", "f();"),
    "erased": ("import std.functional;\n", "std::function<void()> f{[]() -> void { state.n = 6; }};", "f();"),
    "borrowed_callable": ("import std.functional;\n", "auto act = []() -> void { state.n = 6; }; std::function_ref<void()> f{act};", "f();"),
    "destructor_behind_interface": ("import std.memory;\ninterface Action { int act(); };\nclass Kind : public Action {\npublic:\n  Kind() = default;\n"
                                    "  int act() override { return 1; }\n  ~Kind() { state.n = 6; }\n};\n",
                                    "mut std::unique_ptr<Action> own = std::upcast_unique<Action, Kind>(std::make_unique<Kind>());", "own.reset();"),
}
# A write to more or to less than what is borrowed, and one beside it: what is borrowed, what is written, whether that is right.
WRITTEN_PLACES = {
    "whole_state": ("state.n", "&s.n", "state = State();", "*s = State::new();", True),
    "field_of_borrowed": ("state", "&*s", "state.n = 6;", "s.n = 6;", True),
    "element_cleared": ("state.list[0u64]", "&s.list[0]", "state.list.clear();", "s.list.clear();", True),
    "list_assigned": ("state.list[0u64]", "&s.list[0]", "state.list = std::vector<int>();", "s.list = vec![];", True),
    "element_of_borrowed": ("state.list", "&s.list", "state.list[0u64] = 6;", "s.list[0] = 6;", True),
    "other_index": ("state.list[0u64]", "&s.list[0]", "state.list[at] = 6;", "s.list[at] = 6;", True),
    "array_index": ("state.row[0]", "&s.row[0]", "state.row[int(at)] = 6;", "s.row[at] = 6;", True),
    "array_other": ("state.row[0]", "{ let [a, b] = &mut s.row; (a, b) }", "state.row[1] = 6;", "*r.1 = 6;", False),
    "other_field": ("state.n", "&s.n", "state.list.push_back(6);", "s.list.push(6);", False),
    "receiver_is_argument": ("state.n", "&s.n", "state.add(state.n);", "{ let k = s.n; s.add(&k); }", True)}


def global_writer() -> tuple[Route, ...]:
    routes = []
    state = ("class State {\npublic:\n  mut int n = 1;\n  mut int[2] row = {1, 2};\n  mut std::vector<int> list{};\n  State() = default;\n"
             "  void add(int& by) mut { this.n = by; }\n};\nmut State state = State();\n")
    rust = ("struct State { n: i32, row: [i32; 2], list: Vec<i32> }\nimpl State {\n  fn new() -> Self { State { n: 1, row: [1, 2], list: vec![] } }\n"
            "  fn add(&mut self, by: &i32) { self.n = *by; }\n}\n")

    def add(name: str, declares: tuple[str, str], before: tuple[str, str], borrowed: tuple[str, str], write: tuple[str, str],
            use: tuple[str, str], wrong: bool) -> None:
        first = "\n".join(line for line in declares[0].splitlines() if line.startswith("import "))
        rest = "\n".join(line for line in declares[0].splitlines() if not line.startswith("import "))
        for side in ("wrong", "right") if wrong else ("together",):
            texts = []
            for at, head in enumerate((f"{first}\n{state}{rest}\nint run(uint64_t at) {{\n  mut int m = 0; state.list.push_back(1); state.list.push_back(2);\n  ",
                                       f"{rust}{declares[1]}fn run(s: &mut State, at: usize) -> i32 {{\n  let mut m = 0; s.list.push(1); s.list.push(2);\n  ")):
                steps = [(f"auto& r = {borrowed[0]};", f"let r = {borrowed[1]};")[at], write[at], use[at]]
                if side == "right":
                    steps[1:] = steps[:0:-1]
                texts.append(head + "\n  ".join(filter(None, [before[at], *steps])) + ("\n  return m;\n}\n", "\n  m\n}\n")[at])
            routes.append(declared(f"{name}_{side}", tuple(texts), ("", "let mut state = State::new();"),
                                   ("int n = run(1u64);", "let n = run(&mut state, 1);"), side == "wrong",
                                   f"{name}_right" if side == "wrong" else "", "global_writer"))
    for name, (declares, before, write) in WRITERS.items():
        drops = name.startswith("destructor")
        add(name, (declares, RUST_DROP[0] if drops else RUST_WRITE), (before, ""), ("state.n", "&s.n"),
            (write, RUST_DROP[1] if drops else "touch(s);"), ("m = m + r;", "m += *r;"), True)
    for name, (place, rust_place, write, rust_write, wrong) in WRITTEN_PLACES.items():
        part = {"state": (".n", ".n"), "state.list": ("[0u64]", "[0]")}.get(place)
        if name == "array_other":
            part = ("", ".0")
        use = (f"m = m + r{part[0]};", f"m += r{part[1]};" if name != "array_other" else "m += *r.0;") if part else ("m = m + r;", "m += *r;")
        if name == "receiver_is_argument":
            use = ("", "")
            routes += [declared(f"{name}_{side}", (f"{state}int run(uint64_t at) {{ {body[0]} return state.n; }}\n",
                                                   f"{rust}fn run(s: &mut State, at: usize) -> i32 {{ {body[1]} s.n }}\n"),
                                ("", "let mut state = State::new();"), ("int n = run(1u64);", "let n = run(&mut state, 1);"), side == "wrong",
                                f"{name}_right" if side == "wrong" else "", "global_writer")
                       for side, body in (("wrong", ("state.add(state.n);", "s.add(&s.n);")), ("right", ("int k = state.n; state.add(k);", "let k = s.n; s.add(&k);")))]
            continue
        add(name, ("", ""), ("", ""), (place, rust_place), (write, rust_write), use, wrong)
    return tuple(routes)


GLOBAL_WRITERS = Group(
    "Something writes a borrowed global where the program shows no call: an allocator, a destructor, an operator, an initializer. "
    "Rust passes the state to a plain function that stands for it, so only the conflict is compared, not how it comes about.",
    (Shape("global_writer", global_writer(), approximate="the state is a parameter, and a plain call stands for the hidden one"),))



# A task runs on after its call. How it is kept, and what happens to the object that it borrows
# before `await`, decide. `x` is the object, `o` another one.
KEPT_TASKS = (
    "import std.async;\n"
    "class Num {\npublic:\n  mut int n = 1;\n  Num() = default;\n  void set() mut { this.n = 6; }\n"
    "  async int get() { await std::async::yield_now(); return this.n; }\n"
    "  async int bump() mut { await std::async::yield_now(); this.n = 5; return this.n; }\n};\n"
    "class Sees<lifetime a> {\npublic:\n  Num&<a> at;\n  Sees(Num&<a> at) : at(at) {}\n};\n"
    "class Guard<lifetime a> {\npublic:\n  mut Num&<a> at;\n  Guard(mut Num&<a> at) : at(at) {}\n  ~Guard() { this.at.n = 4; }\n};\n"
    "async int tick() { await std::async::yield_now(); return 0; }\n"
    "async int look(Num& x) { await std::async::yield_now(); return x.n; }\n"
    "async int fill(mut Num& x) { await std::async::yield_now(); x.n = 3; return x.n; }\n"
    "async int view(Sees v) { await std::async::yield_now(); return v.at.n; }\n"
    "async int two(Num& o, Num& x) { await std::async::yield_now(); return o.n + x.n; }\n"
    "async int guarded(mut Num& x) { Guard<_> guard{x}; await std::async::yield_now(); return 2; }\n"
    "std::task<int> through(std::task<int> task) { return task; }\nvoid touch(mut Num& x) { x.n = 6; }\n"
    "class Job {\npublic:\n  mut std::task<int> work;\n  Job(std::task<int> work) : work(std::move(work)) {}\n};\n",
    "use std::future::Future;\nasync fn yield_now() {}\nstruct Num { n: i32 }\nimpl Num {\n  fn new() -> Self { Num { n: 1 } }\n"
    "  fn set(&mut self) { self.n = 6; }\n  async fn get(&self) -> i32 { yield_now().await; self.n }\n"
    "  async fn bump(&mut self) -> i32 { yield_now().await; self.n = 5; self.n }\n}\nstruct Sees<'a> { at: &'a Num }\n"
    "struct Guard<'a> { at: &'a mut Num }\nimpl Drop for Guard<'_> { fn drop(&mut self) { self.at.n = 4; } }\n"
    "async fn tick() -> i32 { yield_now().await; 0 }\nasync fn look(x: &Num) -> i32 { yield_now().await; x.n }\n"
    "async fn fill(x: &mut Num) -> i32 { yield_now().await; x.n = 3; x.n }\nasync fn view(v: Sees<'_>) -> i32 { yield_now().await; v.at.n }\n"
    "async fn two(o: &Num, x: &Num) -> i32 { yield_now().await; o.n + x.n }\n"
    "async fn guarded(x: &mut Num) -> i32 { let _guard = Guard { at: x }; yield_now().await; 2 }\n"
    "fn through<F: Future<Output = i32>>(task: F) -> F { task }\nfn cancel<F: Future<Output = i32>>(task: F) -> F { task }\n"
    "async fn all<F: Future<Output = i32>, G: Future<Output = i32>>(f: F, g: G) -> (i32, i32) { (f.await, g.await) }\n"
    "fn touch(x: &mut Num) { x.n = 6; }\nstruct Job<F> { work: F }\nimpl<F> Job<F> { fn take(self) -> F { self.work } }\n"
    "fn check(n: i32) -> Result<i32, i32> { if n > 0 { Ok(n) } else { Err(n) } }\nfn run_task<F: Future<Output = i32>>(_f: F) -> i32 { 3 }\n")
# What stands before the call, and the call. The first four only read.
TASK_LENDS = {
    "argument": ("", "look(x)", "", "look(&x)"),
    "object": ("", "view(Sees<_>(x))", "", "view(Sees { at: &x })"),
    "method": ("", "x.get()", "", "x.get()"),
    "capture": ("auto f = async [&x]() -> int { await std::async::yield_now(); return x.n; };", "f()",
                "let f = async || { yield_now().await; x.n };", "f()"),
    "second": ("", "two(o, x)", "", "two(&o, &x)"),
    "mut_argument": ("", "fill(x)", "", "fill(&mut x)"),
    "mut_method": ("", "x.bump()", "", "x.bump()"),
    "mut_capture": ("mut auto f = async [mut &x]() -> int { await std::async::yield_now(); x.n = 3; return x.n; };", "f()",
                    "let mut f = async || { yield_now().await; x.n = 3; x.n };", "f()"),
    # The task's own object writes when the task ends, also after a request to cancel it.
    "destructor": ("", "guarded(x)", "", "guarded(&mut x)")}
# How the task `$` is kept, and how it ends.
TASK_KEEPS = {
    "local": ("auto t = $;", "await t", "let t = $;", "t.await"),
    "moved": ("auto u = $; auto t = std::move(u);", "await t", "let u = $; let t = u;", "t.await"),
    "in_object": ("mut Job job{$};", "await std::move(job.work)", "let job = Job { work: $ };", "job.take().await"),
    "cancelled": ("auto u = $; auto t = std::async::cancel(std::move(u));", "await t", "let u = $; let t = cancel(u);", "t.await"),
    "relayed": ("auto t = through($);", "await t", "let t = through($);", "t.await"),
    "combined": ("auto t = std::async::all($, look(o));", "(await t).first", "let t = all($, look(&o));", "t.await.0")}
TASK_BETWEEN = {
    "changed": ("x.n = 6;", "x.n = 6;"),
    "method": ("x.set();", "x.set();"),
    "function": ("touch(x);", "touch(&mut x);"),
    "replaced": ("x = Num();", "x = Num::new();"),
    "moved": ("Num y = std::move(x); m = m + y.n;", "let y = x; m += y.n;"),
    "suspended": ("m = m + await tick(); x.n = 6;", "m += tick().await; x.n = 6;"),
    "other_task": ("m = m + await fill(x);", "m += fill(&mut x).await;"),
    "read": ("m = m + x.n;", "m += x.n;")}


def kept_tasks() -> tuple[Route, ...]:
    routes, dimensions = [], (TASK_LENDS, TASK_KEEPS, TASK_BETWEEN)
    first = tuple(next(iter(values)) for values in dimensions)

    def add(name: str, wrong: tuple[str, str], right: tuple[str, str], together: bool = False) -> None:
        for side, texts in (("together" if together else "wrong", wrong), ("right", right)):
            routes.append(declared(f"{name}_{side}", tuple(a + b for a, b in zip(KEPT_TASKS, texts)), ("int n = 1;", "let n = 1;"),
                                   TASK_STEPS, side == "wrong", f"{name}_right" if side == "wrong" else "", "kept_task"))

    def body(steps: tuple[str, str]) -> tuple[str, str]:
        return (f"async int go() {{ mut Num x{{}}; Num o{{}}; mut int m = 0; {steps[0]} return m; }}\n",
                f"async fn go() -> i32 {{ let mut x = Num::new(); let o = Num::new(); let mut m = 0; {steps[1]} m }}\n")
    for lend, keep, event in product(*dimensions):
        if sum(a != b for a, b in zip((lend, keep, event), first)) > 2:
            continue
        shared = list(TASK_LENDS).index(lend) < 5
        starts = tuple(f"{TASK_LENDS[lend][at]} {TASK_KEEPS[keep][at].replace('$', TASK_LENDS[lend][at + 1])}" for at in (0, 2))
        ends = (f"m = m + {TASK_KEEPS[keep][1]};", f"m += {TASK_KEEPS[keep][3]};")
        between = TASK_BETWEEN[event]
        add(f"{lend}_{keep}_{event}", body(tuple(" ".join(all_) for all_ in zip(starts, between, ends))),
            body(tuple(" ".join(all_) for all_ in zip(starts, ends, between))), together=shared and event == "read")
    # `?` leaves the function and waits for the task, which writes before it ends.
    checks = "expected<int, int> check(int n) { if (n > 0) { return n; } return unexpected(n); }\n"
    for lend in ("argument", "mut_argument", "destructor"):
        starts = tuple(f"{TASK_LENDS[lend][at]} {TASK_KEEPS['local'][at].replace('$', TASK_LENDS[lend][at + 1])}" for at in (0, 2))
        leave, wait = ("m = m + ?check(x.n);", "m += check(x.n)?;"), ("m = m + await t;", "m += t.await;")
        def leaving(*steps: tuple[str, str]) -> tuple[str, str]:
            gti, rust = (" ".join(one) for one in zip(*steps))
            return (f"{checks}async expected<int, int> part() {{ mut Num x{{}}; mut int m = 0; {gti} return m; }}\n"
                    "async int go() { auto r = await part(); return r.has_value() ? 1 : 0; }\n",
                    f"async fn part() -> Result<i32, i32> {{ let mut x = Num::new(); let mut m = 0; {rust} Ok(m) }}\n"
                    "async fn go() -> i32 { if part().await.is_ok() { 1 } else { 0 } }\n")
        add(f"{lend}_question", leaving(starts, leave, wait), leaving(starts, wait, leave), together=lend == "argument")
    # Any other task may run at an `await`, and it can change a global that this one still borrows.
    state = ("mut Num state{};\nasync int writer() { await std::async::yield_now(); state.n = 6; return 0; }\n", "")
    start = ("async int go() { auto w = writer(); int m = await reader(); return m + await w; }\n",
             "async fn go() -> i32 { let mut state = Num::new(); reader(&mut state).await }\n")
    for name, wait in (("yields", ("await std::async::yield_now();", "fill(state).await;")),
                       ("calls", ("[[discard]] await tick();", "fill(state).await;"))):
        for_both = [tuple(a + b + c for a, b, c in zip(state, (
            f"async int reader() {{ {gti.replace('!', wait[0])} }}\n",
            f"async fn reader(state: &mut Num) -> i32 {{ {rust.replace('!', wait[1])} }}\n"), start)) for gti, rust in (
                ("int& r = state.n; ! return r;", "let r = &state.n; ! *r"),
                ("int r = state.n; ! return r;", "let r = state.n; ! r"))]
        add(f"global_{name}", *for_both)
    # A group keeps its tasks beyond the call, so they may borrow nothing.
    group = ("mut std::async::task_group<int> group{}; group.spawn($); m = m + (await group.next()).value(); await std::move(group);",
             "let mut group = Group { tasks: vec![] }; group.spawn($); m += group.tasks.pop().unwrap().await;")
    kind = ("import std.optional;\n", "use std::pin::Pin;\nstruct Group { tasks: Vec<Pin<Box<dyn Future<Output = i32>>>> }\n"
            "impl Group { fn spawn(&mut self, task: impl Future<Output = i32> + 'static) { self.tasks.push(Box::pin(task)); } }\n")
    for lend in ("argument", "object", "method", "mut_argument"):
        calls = tuple((TASK_LENDS[lend][at], "tick()") for at in (1, 3))
        texts = [body(tuple(group[at].replace("$", calls[at][side]) for at in (0, 1))) for side in (0, 1)]
        # An import has to come before everything else, and the class text comes first here.
        for side, text in zip(("wrong", "right"), texts):
            routes.append(declared(f"{lend}_group_{side}", (kind[0] + KEPT_TASKS[0] + text[0], KEPT_TASKS[1] + kind[1] + text[1]),
                                   ("int n = 1;", "let n = 1;"), TASK_STEPS, side == "wrong", f"{lend}_group_right" if side == "wrong" else "",
                                   "kept_task"))
    return tuple(routes)


STATEMENT_ENDS = Group(
    "A temporary of Rust ends with its statement too, and a local with its block, on every way out. "
    "Rust has no macro that returns from itself; a labelled block stands for it.",
    (Shape("statement_end", statement_ends()), Shape("block_end", block_ends())))
TASK_BORROWS = Group(
    "A task borrows the closure that it runs, as the future of an `AsyncFn` does. Rust boxes a stored one.",
    (Shape("task_borrow", task_borrows()),))


# A closure whose parameters are a pack holds `held` beside it. `$` is what its body puts into the list.
PACK_VIEW = ("struct Seen<lifetime a> { int&<a> n; Seen(int&<a> n) : n(n) {} };\n",
             "#[derive(Clone, Copy)]\nstruct Seen<'a> { n: &'a i32 }\n")
PACK_CAPTURES = {"value": ("[held, mut &out]", "move "), "reference": ("[&held, mut &out]", ""),
                 "moved": ("[held = std::move(held), mut &out]", "move ")}
PACKS = {  # the arguments, the parameters in Rust, and those of the function that stores the passed view
    "empty": ("", "", "", ""), "one": ("Seen<_>(y)", "Seen { n: &y }", "p: Seen<$>", "Seen<$> p"),
    "three": ("1, Seen<_>(y), 2", "1, Seen { n: &y }, 2", "i: i32, p: Seen<$>, j: i32", "int i, Seen<$> p, int j")}


def closure_packs() -> tuple[Route, ...]:
    routes = []
    for (capture, (gti_held, rust_held)), (pack, (values, rust_values, rust_lanes, lanes)), stored in product(
            PACK_CAPTURES.items(), PACKS.items(), ("held", "passed")):
        if pack == "empty" and stored == "passed":
            continue
        names = ", ".join(part.split(":")[0] for part in rust_lanes.split(", ") if part)
        own, other = ("k", "h") if stored == "held" else ("h", "k")
        for side, changed in (("wrong", "x" if stored == "held" else "y"), ("right", "y" if stored == "held" else "x")):
            gti = (PACK_VIEW[0] + (f"void put<lifetime a>(mut std::vector<Seen<a>>& out, {lanes.replace('$', 'a')}) {{ out.push_back(p); }}\n"
                                   if stored == "passed" else "") +
                   f"void add<lifetime k, lifetime h, Args...>(mut std::vector<Seen<k>>& out, Seen<{own}> start, "
                   f"Args{'<k>' if stored == 'passed' else ''}... args) {{ mut Seen<{own}> held = start; "
                   f"mut auto f = {gti_held}(Args... rest) -> int {{ {'out.push_back(held)' if stored == 'held' else 'put(out, rest...)'}; "
                   "return held.n; }; [[discard]] f(args...); }\n"
                   f"int go() {{ mut int x = 1; mut int y = 2; mut std::vector<Seen<_>> out{{}}; "
                   f"add(out, Seen<_>(x){', ' if values else ''}{values}); {changed} = 5; return out[0u64].n; }}\n")
            more = rust_lanes.replace("$", f"'{other}")
            pushed = "held" if stored == "held" else "p"
            ignored = f"let _ = ({names},); " if names else ""
            rust = (PACK_VIEW[1] + f"fn add<'k, 'h>(out: &mut Vec<Seen<'k>>, start: Seen<'{own}>{', ' if more else ''}{more}) {{ "
                    f"let held = start; let mut f = {rust_held}|{more}| -> i32 {{ {ignored}out.push({pushed}); *held.n }}; f({names}); }}\n"
                    f"fn go() -> i32 {{ let mut x = 1; let mut y = 2; let mut out = Vec::new(); "
                    f"add(&mut out, Seen {{ n: &x }}{', ' if values else ''}{rust_values}); {changed} = 5; *out[0].n + x - x + y - y }}\n")
            name = f"{capture}_{pack}_{stored}"
            routes.append(declared(f"{name}_{side}", (gti, rust), ("int n = 1;", "let n = 1;"), ("int m = go();", "let m = go();"),
                                   side == "wrong", f"{name}_right" if side == "wrong" else "", "closure_pack"))
    return tuple(routes)


# `T<a>` in a body asks that all of `T` outlives `a`. In Rust, a call of `needs` asks the same.
BOUND_USES = {
    "local": ("T<$> copy = item;", "let copy: T = item; needs::<'$, T>();"),
    "reference": ("T<$>& copy = item;", "let copy: &T = &item; needs::<'$, T>();"),
    "argument": ("T copy = same<T<$>>(item);", "let copy: T = item; needs::<'$, T>();"),
    "constructed": ("auto copy = Case<T<$>>(item);", "let copy = Box::new(item); needs::<'$, T>();")}
BOUND_TYPES = {  # `#` is the owner that ends first or not, `x` always ends
    "view": ("Seen<_>(#)", "Seen { n: &# }"), "first": ("Two<_, _>(#, x)", "Two { a: &#, b: &x }"),
    "second": ("Two<_, _>(x, #)", "Two { a: &x, b: &# }"), "nested": ("Case<Seen<_>>(Seen<_>(#))", "Box::new(Seen { n: &# })")}
BOUND_CLASSES = (
    PACK_VIEW[0] + "struct Two<lifetime a, lifetime b> { int&<a> a; int&<b> b; Two(int&<a> a, int&<b> b) : a(a), b(b) {} };\n"
    "class Case<T> { public: T item; Case(T item) : item(item) {} };\nT same<T>(T item) { return item; }\n"
    "int use<T>(T& item) { return 1; }\nint always = 1;\n",
    PACK_VIEW[1] + "#[derive(Clone, Copy)]\nstruct Two<'a, 'b> { a: &'a i32, b: &'b i32 }\n"
    "fn needs<'a, T: 'a>() {}\nfn count<T>(_: &T) -> i32 { 1 }\nstatic ALWAYS: i32 = 1;\n")


def parameter_bounds() -> tuple[Route, ...]:
    routes = []

    def add(name: str, wrong: tuple[str, str], right: tuple[str, str]) -> None:
        for side, texts in (("wrong", wrong), ("right", right)):
            routes.append(declared(f"{name}_{side}", tuple(a + b for a, b in zip(BOUND_CLASSES, texts)), ("int n = 1;", "let n = 1;"),
                                   ("int m = go();", "let m = go();"), side == "wrong", f"{name}_right" if side == "wrong" else "", "parameter_bound"))

    for (use, (gti, rust)), (kind, (made, rust_made)) in product(BOUND_USES.items(), BOUND_TYPES.items()):
        # The static bound belongs to the signature in Rust. `x` is static in both, and only `#` differs.
        add(f"{use}_{kind}_static", *(
            (f"int test<T>(T item) {{ {gti.replace('$', 'static')} return use(copy); }}\n"
             f"int go() {{ int local = 1; return test({re.sub(r'\bx\b', 'always', made).replace('#', owner)}); }}\n",
             f"fn test<T: 'static>(item: T) -> i32 {{ {rust.replace('$', 'static')} count(&copy) }}\n"
             f"fn go() -> i32 {{ let local = 1; let _ = &local; test({re.sub(r'\bx\b', 'ALWAYS', rust_made).replace('#', rust_owner)}) }}\n")
            for owner, rust_owner in (("local", "local"), ("always", "ALWAYS"))))
        # Two written lifetimes on one `T`: right only if the signature relates them.
        add(f"{use}_{kind}_other", *(
            (f"int test<T, lifetime a, lifetime b>(T<a> item, int&<b> shown){' requires outlives<a, b>' if related else ''} "
             f"{{ T<a> kept = item; {gti.replace('$', 'b')} return use(copy) + use(kept); }}\n"
             f"int go() {{ int x = 1; int y = 2; return test({made.replace('#', 'y')}, x); }}\n",
             f"fn test<'a{': $b' if related else ''}, 'b, T: 'a + Copy>(item: T, _: &'b i32) -> i32 ".replace("$", "'") +
             f"{{ let kept: T = item; needs::<'a, T>(); {rust.replace('$', 'b')} count(&copy) + count(&kept) }}\n"
             f"fn go() -> i32 {{ let x = 1; let y = 2; test({rust_made.replace('Box::new(', '(').replace('#', 'y')}, &x) }}\n")
            for related in (False, True)))
    return tuple(routes)


CLOSURE_PACKS = Group(
    "Rust has no parameter pack, so its closure takes as many parameters.", (Shape("closure_pack", closure_packs()),))
PARAMETER_BOUNDS = Group(
    "GTI checks a bound that a body writes on `T` where `T` is known. Rust wants `T: 'static` in the signature, "
    "and refuses `T: 'b` in the body unless the signature shows it.", (Shape("parameter_bound", parameter_bounds()),))


OPERATORS = Group(
    "A declared operator is a method, and its operands are the receiver and the argument. The other "
    "calls that GTI writes without a call are plain calls in Rust.",
    (Shape("declared_operator", declared_operators()), Shape("call_form", call_forms())))


# Closures of the program that the library calls. Rust's functions have the same signatures as GTI's, so that what
# a closure may do with its arguments is the same. By algorithm: the closure's parameters and result, the condition
# on them with `limit`, an argument that is an element, and the call with `act`; the same in Rust.
LIBRARY_CALLS = {
    "sort": (("int& l, int& r", "bool", "l < r + limit", "l", "std::sort(v, std::move(act));"),
             ("l: &i32, r: &i32", "bool", "*l < *r + *limit", "l", "sort(&mut v, act);"),
             "fn sort<F: FnMut(&i32, &i32) -> bool>(v: &mut Vec<i32>, mut f: F) { if f(&v[0], &v[1]) { v.swap(0, 1); } }"),
    "remove_if": (("int& l", "bool", "l > limit", "l", "[[discard]] std::remove_if(v, std::move(act));"),
                  ("l: &i32", "bool", "*l > *limit", "l", "let _ = remove_if(&mut v, act);"),
                  "fn remove_if<F: FnMut(&i32) -> bool>(v: &mut Vec<i32>, mut f: F) -> usize { v.retain(|x| !f(x)); v.len() }"),
    "erase_if": (("int& l", "bool", "l > limit", "l", "std::erase_if(v, std::move(act));"),
                 ("l: &i32", "bool", "*l > *limit", "l", "erase_if(&mut v, act);"),
                 "fn erase_if<F: FnMut(&i32) -> bool>(v: &mut Vec<i32>, mut f: F) { v.retain(|x| !f(x)); }"),
    "any_of": (("int& l", "bool", "l > limit", "l", "[[discard]] std::any_of(v, std::move(act));"),
               ("l: &i32", "bool", "*l > *limit", "l", "let _ = any_of(&v, act);"),
               "fn any_of<'a, F: FnMut(&'a i32) -> bool>(v: &'a Vec<i32>, mut f: F) -> bool { for x in v { if f(x) { return true; } } false }"),
    "count_if": (("int& l", "bool", "l > limit", "l", "[[discard]] std::count_if(v, std::move(act));"),
                 ("l: &i32", "bool", "*l > *limit", "l", "let _ = count_if(&v, act);"),
                 "fn count_if<'a, F: FnMut(&'a i32) -> bool>(v: &'a Vec<i32>, mut f: F) -> usize { let mut n = 0; for x in v { if f(x) { n += 1; } } n }"),
    "for_each": (("int& l", "void", "got = l + limit", "l", "[[discard]] std::for_each(v, std::move(act));"),
                 ("l: &i32", "()", "got = *l + *limit", "l", "for_each(&v, act);"),
                 "fn for_each<'a, F: FnMut(&'a i32)>(v: &'a Vec<i32>, mut f: F) { for x in v { f(x); } }"),
    "find_if": (("int& l", "bool", "l > limit", "l", "[[discard]] std::find_if(v.begin(), v.end(), std::move(act));"),
                ("l: &i32", "bool", "*l > *limit", "l", "let _ = find_if(&v, act);"),
                "fn find_if<'a, F: FnMut(&'a i32) -> bool>(v: &'a Vec<i32>, mut f: F) -> Option<&'a i32> { for x in v { if f(x) { return Some(x); } } None }"),
    "transform": (("int& l", "int", "l + limit", "l", "mut std::vector<int> to{};\n  std::transform(v, to, std::move(act));"),
                  ("l: &i32", "i32", "*l + *limit", "l", "let mut to = Vec::new();\n  transform(&v, &mut to, act);"),
                  "fn transform<'a, F: FnMut(&'a i32) -> i32>(v: &'a Vec<i32>, to: &mut Vec<i32>, mut f: F) { for x in v { to.push(f(x)); } }"),
}


def library_calls_closure() -> tuple[Route, ...]:
    """A closure that the library calls: what it captured changes first, it keeps an element, or it changes the list."""
    routes = []
    imports = ("std.algorithm", "std.functional", "std.utility", "std.vector")
    make = ("mut std::vector<int> v{};\n  v.push_back(3);\n  v.push_back(1);\n  mut int limit = 1;",
            "let mut v = vec![3, 1];\n  let mut limit = 1;")
    for name, (gti, rust, helper) in LIBRARY_CALLS.items():
        functions = ("class At<lifetime a> { public: int&<a> at; At(int&<a> at) : at(at) {} };",
                     f"struct At<'a> {{ at: &'a i32 }}\n{helper}"
                     + ("\nfn keep<'a, R, F: FnMut(&'a i32) -> R>(f: F) -> F { f }" if "'a" in helper else ""))

        def closure(captures: str, before: tuple[str, str], condition: bool) -> tuple[str, str]:
            texts = []
            for i, (parameters, result, test, _, _) in enumerate((gti, rust)):
                last = test if condition else {"bool": "true", "int": "1", "i32": "1", "void": "", "()": ""}[result]
                if i and condition:
                    last = last.replace("*limit", "*bound")
                texts.append(f"{'mut ' if 'mut' in captures else ''}auto act = [{captures}]({parameters}) -> {result} {{ {before[0]}{'' if result == 'void' else 'return '}{last}{';' if last else ''} }};"
                             if not i else f"let act = |{parameters}| -> {result} {{ {before[1]}{last}{';' if result == '()' and last else ''} }};")
            return texts[0], texts[1]
        seen = name == "for_each"
        first = tuple("\n  mut int got = 0;" if seen and not i else "\n  let mut got = 0;" if seen else "" for i in (0, 1))
        act = closure("&limit" + (", mut &got" if seen else ""), ("", ""), True)
        routes += scene("library_calls_closure", f"{name}_captured", functions, (
            f"{make[0]}{first[0]}\n  {act[0]}", f"{make[1]}{first[1]}\n  let bound = &limit;\n  {act[1]}"),
            (f"{gti[4]}\n  int n = 1;", f"{rust[4]}\n  let n = 1;"), ("limit = 2;", "limit = 2;"), imports)
        # What the closure keeps outlives the call. An element may only be kept if the algorithm just reads the list.
        reads = "'a" in helper
        if reads:
            act = closure("mut &all", ("all.push_back(At(l)); ", "all.push(At { at: l }); "), False)
            # An annotated parameter would take every lifetime in Rust, and `keep` lets the closure name the list's.
            act = act[0], act[1].replace("let act = |l: &i32|", "let act = keep(|l|").replace(" };", " });")
            routes += scene("library_calls_closure", f"{name}_keeps_element", functions, (
                f"{make[0]}\n  mut std::vector<At<_>> all{{}};\n  {act[0]}\n  {gti[4]}", f"{make[1]}\n  let mut all: Vec<At> = Vec::new();\n  {act[1]}\n  {rust[4]}"),
                ("int n = all[0u64].at - 2;", "let n = *all[0].at - 2;"), ("v.push_back(2);", "v.push(2);"), imports)
        for wrong in (False, True):
            kept = (("mut std::vector<At<_>> all{};", "all.push_back(At(l)); "), ("let mut all: Vec<At> = Vec::new();", "all.push(At { at: l }); ")) if wrong else (
                ("mut std::vector<int> all{};", "all.push_back(l); "), ("let mut all: Vec<i32> = Vec::new();", "all.push(*l); "))
            act = closure("mut &all", (kept[0][1], kept[1][1]), False)
            if not (reads and wrong):
                routes.append(library_call(f"{name}_{'keeps_element' if wrong else 'keeps_copy'}", functions, imports, wrong, f"{name}_keeps_copy", (
                    f"{make[0]}\n  {kept[0][0]}\n  {act[0]}\n  {gti[4]}\n  int n = all.size() > 9u64 ? 2 : 1;",
                    f"{make[1]}\n  {kept[1][0]}\n  {act[1]}\n  {rust[4]}\n  let n = if all.len() > 9 {{ 2 }} else {{ 1 }};")))
            other = "v" if wrong else "w"
            act = closure(f"mut &{other}", (f"{other}.push_back(7); ", f"{other}.push(7); "), False)
            routes.append(library_call(f"{name}_changes_{'its_list' if wrong else 'other_list'}", functions, imports, wrong, f"{name}_changes_other_list", (
                f"{make[0]}\n  mut std::vector<int> w{{}};\n  {act[0]}\n  {gti[4]}\n  int n = 1;",
                f"{make[1]}\n  let mut w: Vec<i32> = Vec::new();\n  {act[1]}\n  {rust[4]}\n  let n = 1;")))
    return tuple(routes)


def library_call(name: str, functions: tuple[str, str], imports, wrong: bool, twin: str, body: tuple[str, str],
                 shape: str = "library_calls_closure") -> Route:
    return variant(name, T(*functions), NONE, T(*body), Pair("n", "n"), None, repeatable=False, inner=True, never=wrong,
                   owners=("int",), holders=ONE, imports=imports, twin=f"{shape}.{twin}" if wrong else "")


# A closure that borrows a part of an object, and what then happens to the object.
SHELF = ("class At<lifetime a> { public: int&<a> at; At(int&<a> at) : at(at) {} };\n"
         "class Shelf {\npublic:\n  mut int n = 1;\n  mut std::vector<int> list{};\n  Shelf() { this.list.push_back(1); }\n"
         "  int& get() { return this.n; }\n  mut int& slot() mut { return this.n; }\n  At<this> view() { return At<_>(this.n); }\n"
         "  void set() mut { this.n = 2; this.list.push_back(2); }\n"
         "  int ask<F>(F& act) { int k = act(); return k + this.n - 1; }\n  int change<F>(F& act) mut { this.n = 2; return act(); }\n};\n"
         "int late<F>(F& act, mut Shelf& shelf) { shelf.set(); return act(); }",
         "struct At<'a> { at: &'a i32 }\nstruct Shelf { n: i32, list: Vec<i32> }\nimpl Shelf {\n"
         "  fn new() -> Self { Shelf { n: 1, list: vec![1] } }\n  fn get(&self) -> &i32 { &self.n }\n"
         "  fn slot(&mut self) -> &mut i32 { &mut self.n }\n  fn view(&self) -> At<'_> { At { at: &self.n } }\n"
         "  fn set(&mut self) { self.n = 2; self.list.push(2); }\n"
         "  fn ask<F: Fn() -> i32>(&self, act: &F) -> i32 { act() + self.n - 1 }\n"
         "  fn change<F: Fn() -> i32>(&mut self, act: &F) -> i32 { self.n = 2; act() }\n}\n"
         "fn late<F: Fn() -> i32>(act: &F, shelf: &mut Shelf) -> i32 { shelf.set(); act() }")
SHELVES = ("mut Shelf shelf{};\n  mut Shelf other{};", "let mut shelf = Shelf::new();\n  let mut other = Shelf::new();")
# What the closure takes: a statement before it, its capture and its result, then the same in Rust.
SHELF_PARTS = {
    "field": (("int& at = shelf.n;", "&at", "at"), ("let at = &shelf.n;", "*at")),
    "getter": (("int& at = shelf.get();", "&at", "at"), ("let at = shelf.get();", "*at")),
    "element": (("int& at = shelf.list[0u64];", "&at", "at"), ("let at = &shelf.list[0];", "*at")),
    "view": (("At<_> at = shelf.view();", "&at", "at.at"), ("let at = shelf.view();", "*at.at")),
    "view_by_value": (("At<_> at = shelf.view();", "at", "at.at"), ("let at = shelf.view();", "*at.at")),
    "object": (("", "&shelf", "shelf.n"), ("", "shelf.n")),
    "slot": (("mut int& at = shelf.slot();", "mut &at", "at"), ("let at = shelf.slot();", "*at")),
}
SHELF_EVENTS = {
    "set": ("shelf.set();", "shelf.set();"),
    "written": ("shelf.n = 2;", "shelf.n = 2;"),
    "replaced": ("shelf = Shelf();", "shelf = Shelf::new();"),
    "moved": ("Shelf gone = std::move(shelf);", "let _gone = shelf;"),
}


def closure_over_storage() -> tuple[Route, ...]:
    """A closure borrows an object's own storage, and the object changes, moves, or goes with the closure into a call."""
    routes = []
    imports = ("std.utility", "std.vector")
    for part, (gti, rust) in SHELF_PARTS.items():
        made = tuple("\n  ".join(filter(None, (SHELVES[i], *lines))) for i, lines in enumerate((
            (gti[0], f"auto act = [{gti[1]}]() -> int {{ return {gti[2]}; }};"), (rust[0], f"let act = || -> i32 {{ {rust[1]} }};"))))
        shelf = SHELF
        if part == "slot":
            # A closure that writes is called through a `mut` reference.
            shelf = SHELF[0].replace("F& act", "mut F& act"), SHELF[1].replace("Fn() -> i32", "FnMut() -> i32").replace("act: &F", "act: &mut F")
            made = made[0].replace("auto act", "mut auto act"), made[1].replace("let act", "let mut act")
        for event, change in SHELF_EVENTS.items():
            routes += scene("closure_over_storage", f"{part}_{event}", shelf, made, ("int n = act();", "let n = act();"), change, imports)
        for name, wrong, call in (
                ("late", True, ("late(act, shelf)", "late(&act, &mut shelf)")), ("late", False, ("late(act, other)", "late(&act, &mut other)")),
                ("change", True, ("shelf.change(act)", "shelf.change(&act)")), ("change", False, ("other.change(act)", "other.change(&act)")),
                *(() if part == "slot" else (("ask", None, ("shelf.ask(act)", "shelf.ask(&act)")),))):
            if part == "slot":
                call = call[0], call[1].replace("&act", "&mut act")
            routes.append(library_call(f"{part}_{name}{'' if wrong is None else '_itself' if wrong else '_other'}", shelf, imports, bool(wrong),
                                       f"{part}_{name}_other", (f"{made[0]}\n  int n = {call[0]};", f"{made[1]}\n  let n = {call[1]};"), "closure_over_storage"))
    return tuple(routes)


# A class with two interfaces, and an interface that extends another one.
def interfaces(way: str) -> tuple[Route, ...]:
    both = {"two": ("public First, public Second", "interface Second { int& second(); void write() mut; };",
                    "trait Second { fn second(&self) -> &i32; fn write(&mut self); }"),
            "chain": ("public Second", "interface Second : public First { int& second(); void write() mut; };",
                      "trait Second: First { fn second(&self) -> &i32; fn write(&mut self); }")}[way]
    functions = (
        f"interface First {{ int& first(); }};\n{both[1]}\nclass Both<lifetime a> : {both[0]} {{\n  int&<a> at;\n  mut int own = 1;\npublic:\n"
        "  Both(int&<a> at) : at(at) {}\n  int& first() override { return this.at; }\n  int& second() override { return this.own; }\n"
        "  void write() mut override { this.own = 2; }\n};\nint& ask_first(First& x) { return x.first(); }\nint& ask_second(Second& x) { return x.second(); }",
        f"trait First {{ fn first(&self) -> &i32; }}\n{both[2]}\nstruct Both<'a> {{ at: &'a i32, own: i32 }}\n"
        "impl<'a> First for Both<'a> { fn first(&self) -> &i32 { self.at } }\n"
        "impl<'a> Second for Both<'a> { fn second(&self) -> &i32 { &self.own } fn write(&mut self) { self.own = 2; } }\n"
        "fn ask_first(x: &dyn First) -> &i32 { x.first() }\nfn ask_second(x: &dyn Second) -> &i32 { x.second() }")
    make = ("mut int num = 1;\n  mut Both<_> both{num};", "let mut num = 1;\n  let mut both = Both { at: &num, own: 1 };")
    ways = {
        "object": (("int& kept = both.{};", "let kept = both.{};"), ("first", "second")),
        "first": (("First& face = both;\n  int& kept = face.{};", "let face: &dyn First = &both;\n  let kept = face.{};"), ("first",)),
        "second": (("Second& face = both;\n  int& kept = face.{};", "let face: &dyn Second = &both;\n  let kept = face.{};"),
                   ("second", "first") if way == "chain" else ("second",)),
        "function": (("int& kept = ask_{}(both);", "let kept = ask_{}(&both);"), ("first", "second")),
    }
    if way == "chain":
        ways["up"] = (("Second& high = both;\n  First& face = high;\n  int& kept = face.{};",
                       "let high: &dyn Second = &both;\n  let face: &dyn First = high;\n  let kept = face.{};"), ("first",))
    routes = []
    for name, (texts, methods) in ways.items():
        for method in methods:
            said = method if name == "function" else f"{method}()"
            for event, change in (("owner_written", ("num = 2;", "num = 2;")), ("object_written", ("both.write();", "both.write();")),
                                  ("object_moved", ("Both<_> gone = std::move(both);", "let _gone = both;"))):
                routes += scene(f"{way}_interfaces", f"{name}_{method}_{event}", functions,
                                tuple(f"{make[i]}\n  {texts[i].replace('{}', said)}" for i in (0, 1)),
                                ("int n = kept;", "let n = *kept;"), change)
    # A write through one interface while the other one lends.
    for seen, method in (("First", "first"), ("Second", "second")):
        routes += scene(f"{way}_interfaces", f"{method}_lent_written_through_second", functions,
                        (f"{make[0]}\n  {seen}& face = both;\n  int& kept = face.{method}();", f"{make[1]}\n  let face: &dyn {seen} = &both;\n  let kept = face.{method}();"),
                        ("int n = kept;", "let n = *kept;"), ("mut Second& other = both;\n  other.write();", "let other: &mut dyn Second = &mut both;\n  other.write();"))
    return tuple(routes)


def interface_sinks() -> tuple[Route, ...]:
    """The second interface, or the one that is extended, takes the borrow and keeps it."""
    routes = []
    for way, (gti, rust) in {
        "two": (("interface Counts { int count(); };\ninterface Keeps<lifetime a> { void keep(int&<a> x) mut; };", "public Counts, public Keeps<a>"),
                "trait Counts { fn count(&self) -> i32; }\ntrait Keeps<'a> { fn keep(&mut self, x: &'a i32); }"),
        "chain": (("interface Counts { int count(); };\ninterface Keeps<lifetime a> : public Counts { void keep(int&<a> x) mut; };", "public Keeps<a>"),
                  "trait Counts { fn count(&self) -> i32; }\ntrait Keeps<'a>: Counts { fn keep(&mut self, x: &'a i32); }")}.items():
        functions = (
            f"class At<lifetime a> {{ public: int&<a> at; At(int&<a> at) : at(at) {{}} }};\n{gti[0]}\n"
            f"class List<lifetime a> : {gti[1]} {{\npublic:\n  mut std::vector<At<a>> all{{}};\n  List() {{}}\n"
            "  int count() override { return this.all[0u64].at; }\n  void keep(int&<a> x) mut override { this.all.push_back(At<a>(x)); }\n};\n"
            "void give<lifetime a>(mut Keeps<a>& to, int&<a> x) { to.keep(x); }",
            f"struct At<'a> {{ at: &'a i32 }}\n{rust}\nstruct List<'a> {{ all: Vec<At<'a>> }}\n"
            "impl<'a> Counts for List<'a> { fn count(&self) -> i32 { *self.all[0].at } }\n"
            "impl<'a> Keeps<'a> for List<'a> { fn keep(&mut self, x: &'a i32) { self.all.push(At { at: x }); } }\n"
            "fn give<'a>(to: &mut dyn Keeps<'a>, x: &'a i32) { to.keep(x); }")
        make = ("mut int num = 1;\n  mut List<_> list{};", "let mut num = 1;\n  let mut list = List { all: Vec::new() };")
        for name, store in (("object", ("list.keep(num);", "list.keep(&num);")),
                            ("interface", ("{ mut Keeps<_>& to = list; to.keep(num); }", "{ let to: &mut dyn Keeps = &mut list; to.keep(&num); }")),
                            ("function", ("give(list, num);", "give(&mut list, &num);"))):
            for use, read in (("object", ("int n = list.count();", "let n = list.count();")),
                              ("interface", ("Counts& face = list;\n  int n = face.count();", "let face: &dyn Counts = &list;\n  let n = face.count();"))):
                routes += scene("interface_sinks", f"{way}_{name}_{use}", functions, tuple(f"{make[i]}\n  {store[i]}" for i in (0, 1)),
                                read, ("num = 2;", "num = 2;"), ("std.vector",))
    return tuple(routes)


# A conformance block whose functions lend what they get, or keep it.
CONFORMS = ("class At<lifetime a> { public: int&<a> at; At(int&<a> at) : at(at) {} };\n"
            "concept named<T> {\n  int&<a> number<lifetime a>(T&<a> value);\n  mut int&<a> slot<lifetime a>(mut T&<a> value);\n  void keep<lifetime a>(T&<a> value, mut std::vector<At<a>>& all);\n};\n"
            "class Home { public: mut int n = 1; mut int m = 1; Home() = default; };\n"
            "for concept named<Home> {\n  int&<a> number<lifetime a>(Home&<a> value) { return value.n; }\n  mut int&<a> slot<lifetime a>(mut Home&<a> value) { return value.n; }\n"
            "  void keep<lifetime a>(Home&<a> value, mut std::vector<At<a>>& all) { all.push_back(At<a>(value.n)); }\n};\n"
            "int&<a> number_of<T, lifetime a>(T&<a> value) requires named<T> { return named<T>::number(value); }\n"
            "mut int&<a> spot<T, lifetime a>(mut T&<a> value) requires named<T> { return named<T>::slot(value); }\n"
            "void fill<T, lifetime a>(T&<a> value, mut std::vector<At<a>>& all) requires named<T> { named<T>::keep(value, all); }",
            "struct At<'a> { at: &'a i32 }\ntrait Named {\n  fn number(&self) -> &i32;\n  fn slot(&mut self) -> &mut i32;\n  fn keep<'a>(&'a self, all: &mut Vec<At<'a>>);\n}\n"
            "struct Home { n: i32, m: i32 }\nimpl Named for Home {\n  fn number(&self) -> &i32 { &self.n }\n  fn slot(&mut self) -> &mut i32 { &mut self.n }\n"
            "  fn keep<'a>(&'a self, all: &mut Vec<At<'a>>) { all.push(At { at: &self.n }); }\n}\n"
            "fn number_of<T: Named>(value: &T) -> &i32 { value.number() }\nfn spot<T: Named>(value: &mut T) -> &mut i32 { value.slot() }\n"
            "fn fill<'a, T: Named>(value: &'a T, all: &mut Vec<At<'a>>) { value.keep(all); }")


def conformance() -> tuple[Route, ...]:
    routes = []
    make = ("mut Home home{};", "let mut home = Home { n: 1, m: 1 };")
    for way, (number, slot, keep) in {
        "generic": (("number_of(home)", "number_of(&home)"), ("spot(home)", "spot(&mut home)"), ("fill(home, all)", "fill(&home, &mut all)")),
        "named": (("named<Home>::number(home)", "home.number()"), ("named<Home>::slot(home)", "home.slot()"), ("named<Home>::keep(home, all)", "home.keep(&mut all)"))}.items():
        for kind, made, use in (
                ("number", (f"int& kept = {number[0]};", f"let kept = {number[1]};"), ("int n = kept;", "let n = *kept;")),
                ("slot", (f"mut int& kept = {slot[0]};", f"let kept = {slot[1]};"), ("kept = 1;\n  int n = 1;", "*kept = 1;\n  let n = 1;")),
                ("keep", (f"mut std::vector<At<_>> all{{}};\n  {keep[0]};", f"let mut all: Vec<At> = Vec::new();\n  {keep[1]};"),
                 ("int n = all[0u64].at;", "let n = *all[0].at;"))):
            for event, change in (("written", ("home.n = 2;", "home.n = 2;")), ("other_field", ("home.m = 2;", "home.m = 2;")),
                                  ("moved", ("Home gone = std::move(home);", "let _gone = home;"))):
                routes += scene("conformance", f"{way}_{kind}_{event}", CONFORMS, tuple(f"{make[i]}\n  {made[i]}" for i in (0, 1)), use, change, ("std.utility", "std.vector"))
    return tuple(routes)


# Two `mut` borrows of different parts from one call.
HALVES = ("struct Halves<lifetime a> { mut int&<a> l; mut int&<a> r; Halves(mut int&<a> l, mut int&<a> r) : l(l), r(r) {} };\n"
          "class Two {\npublic:\n  mut int left = 1;\n  mut int right = 2;\n  Two() = default;\n  Halves<this> split() mut { return Halves<_>(this.left, this.right); }\n};\n"
          "Halves<a> split<lifetime a>(mut Two&<a> two) { return Halves<a>(two.left, two.right); }\n"
          "void swap_parts(mut int& l, mut int& r) { int k = l; l = r; r = k; }",
          "struct Halves<'a> { l: &'a mut i32, r: &'a mut i32 }\nstruct Two { left: i32, right: i32 }\n"
          "impl Two { fn split(&mut self) -> Halves<'_> { Halves { l: &mut self.left, r: &mut self.right } } }\n"
          "fn split<'a>(two: &'a mut Two) -> Halves<'a> { Halves { l: &mut two.left, r: &mut two.right } }\n"
          "fn swap_parts(l: &mut i32, r: &mut i32) { std::mem::swap(l, r); }")


def disjoint_halves() -> tuple[Route, ...]:
    routes = []
    make = ("mut Two two{};", "let mut two = Two { left: 1, right: 2 };")
    for way, call in {"function": ("split(two)", "split(&mut two)"), "method": ("two.split()", "two.split()")}.items():
        for use, texts in {
            "both_written": ("both.l = 1;\n  both.r = 1;\n  int n = 1;", "*both.l = 1;\n  *both.r = 1;\n  let n = 1;"),
            "swapped": ("swap_parts(both.l, both.r);\n  int n = 1;", "swap_parts(both.l, both.r);\n  let n = 1;"),
            "taken_apart": ("mut int& l = both.l;\n  mut int& r = both.r;\n  l = 1;\n  r = 1;\n  int n = 1;",
                            "let l = &mut *both.l;\n  let r = &mut *both.r;\n  *l = 1;\n  *r = 1;\n  let n = 1;")}.items():
            for event, change in (("left_written", ("two.left = 3;", "two.left = 3;")), ("right_read", ("int seen_right = two.right;", "let _seen_right = two.right;")),
                                  ("split_again", (f"mut Halves<_> again = {call[0]};\n  again.l = 1;", f"let again = {call[1]};\n  *again.l = 1;"))):
                routes += scene("disjoint_halves", f"{way}_{use}_{event}", HALVES, (f"{make[0]}\n  mut Halves<_> both = {call[0]};", f"{make[1]}\n  let both = {call[1]};"), texts, change)
        for wrong in (False, True):
            routes.append(library_call(f"{way}_{'same' if wrong else 'other'}_half_twice", HALVES, ("std.utility",), wrong, f"{way}_other_half_twice", (
                f"{make[0]}\n  mut Halves<_> both = {call[0]};\n  swap_parts(both.l, both.{'l' if wrong else 'r'});\n  int n = 1;",
                f"{make[1]}\n  let both = {call[1]};\n  swap_parts(both.l, both.{'l' if wrong else 'r'});\n  let n = 1;"), "disjoint_halves"))
    # The function lends one part twice.
    for wrong in (False, True):
        part = "left" if wrong else "right"
        routes.append(library_call(f"{'same' if wrong else 'other'}_part_in_the_body", (
            f"{HALVES[0]}\nHalves<a> bad<lifetime a>(mut Two&<a> two) {{ return Halves<a>(two.left, two.{part}); }}",
            f"{HALVES[1]}\nfn bad<'a>(two: &'a mut Two) -> Halves<'a> {{ Halves {{ l: &mut two.left, r: &mut two.{part} }} }}"), ("std.utility",), wrong, "other_part_in_the_body", (
            f"{make[0]}\n  mut Halves<_> both = bad(two);\n  both.r = 1;\n  int n = 1;", f"{make[1]}\n  let both = bad(&mut two);\n  *both.r = 1;\n  let n = 1;"), "disjoint_halves"))
    return tuple(routes)


# `constexpr for` over the fields of a class. In Rust each step is written out.
FIELDS = ("class At<lifetime a> { public: int&<a> at; At(int&<a> at) : at(at) {} };\nstruct Pair { mut int l; mut int r; Pair(int l, int r) : l(l), r(r) {} };",
          "struct At<'a> { at: &'a i32 }\nstruct Pair { l: i32, r: i32 }")
FILL_BY_FIELDS = ("\nvoid fill<lifetime a>(Pair&<a> x, mut std::vector<At<a>>& all) {\n  constexpr for (auto field : std::meta::fields_of<Pair>()) { all.push_back($(field.get(x))); }\n}",
        "\nfn fill<'a>(x: &'a Pair, all: &mut Vec<At<'a>>) {\n  all.push(At { at: &x.l });\n  all.push(At { at: &x.r });\n}")


def each_field() -> tuple[Route, ...]:
    routes = []
    make = ("mut Pair x{1, 2};\n  mut std::vector<At<_>> all{};", "let mut x = Pair { l: 1, r: 2 };\n  let mut all: Vec<At> = Vec::new();")
    loop = "constexpr for (auto field : std::meta::fields_of<Pair>()) {{ {} }}"
    imports = ("std.meta", "std.utility", "std.vector")

    def steps(text: str) -> str:
        return "\n  ".join(f"{{ {text.replace('$', part)} }}" for part in ("l", "r"))
    for name, fill in {"function": ("fill(x, all);", "fill(&x, &mut all);"), "function_writes_lifetime": ("fill(x, all);", "fill(&x, &mut all);"),
                       "body": (loop.format("all.push_back(At(field.get(x)));"), steps("all.push(At { at: &x.$ });"))}.items():
        for event, change in (("written", ("x.l = 3;", "x.l = 3;")), ("written_in_loop", (loop.format("field.get_mut(x) = 3;"), steps("x.$ = 3;"))),
                              ("moved", ("Pair gone = std::move(x);", "let _gone = x;"))):
            functions = FIELDS if name == "body" else (FIELDS[0] + FILL_BY_FIELDS[0].replace("$", "At" if name == "function" else "At<a>"), FIELDS[1] + FILL_BY_FIELDS[1])
            routes += scene("each_field", f"{name}_{event}", functions, tuple(f"{make[i]}\n  {fill[i]}" for i in (0, 1)), ("int n = all[0u64].at;", "let n = *all[0].at;"), change, imports)
    for wrong in (False, True):
        gti = "int k = field.get(x); " + ("all.push_back(At(k));" if wrong else "all.push_back(At(field.get(x)));")
        rust = "let k = x.$; " + ("all.push(At { at: &k });" if wrong else "all.push(At { at: &x.$ });  let _ = k;")
        routes.append(library_call(f"keeps_{'local' if wrong else 'field'}_of_a_step", FIELDS, imports, wrong, "keeps_field_of_a_step",
                                   (f"{make[0]}\n  {loop.format(gti)}\n  int n = all[0u64].at;", f"{make[1]}\n  {steps(rust)}\n  let n = *all[0].at;"), "each_field"))
        # A step writes to a field while a borrow made before the loop lives.
        gti, rust = ("field.get_mut(x) = 1;", "x.$ = 1;")
        read = (("int n = kept;", "let n = *kept;"), ("int n = 1;", "let n = 1;"))[not wrong]
        routes.append(library_call(f"borrow_before_the_loop_{'read_after' if wrong else 'dropped'}", FIELDS, imports, wrong, "borrow_before_the_loop_dropped",
                                   (f"{make[0]}\n  int& kept = x.l;\n  int k = kept;\n  {loop.format(gti)}\n  {read[0]}", f"{make[1]}\n  let kept = &x.l;\n  let _k = *kept;\n  {steps(rust)}\n  {read[1]}"), "each_field"))
    return tuple(routes)


# Other forms without a pair: a call that consumes its object, and aliases with lifetimes.
def small_forms() -> tuple[Route, ...]:
    routes = []
    make = ("mut int num = 1;\n  mut int more = 1;", "let mut num = 1;\n  let mut more = 1;")
    change = ("num = 2;", "num = 2;")
    once = ("class Once<lifetime a> {\n  int&<a> at;\npublic:\n  Once(int&<a> at) : at(at) {}\n  int operator()() && { return this.at; }\n  int&<a> lend() && { return this.at; }\n};\n"
            "int call<F>(F act) { return std::move(act)(); }",
            "struct Once<'a> { at: &'a i32 }\nimpl<'a> Once<'a> { fn call(self) -> i32 { *self.at } fn lend(self) -> &'a i32 { self.at } }\nfn call(act: Once) -> i32 { act.call() }")
    made = (f"{make[0]}\n  Once<_> once{{num}};", f"{make[1]}\n  let once = Once {{ at: &num }};")
    for name, use in {"called": ("int n = std::move(once)();", "let n = once.call();"),
                      "called_by_generic": ("int n = call(std::move(once));", "let n = call(once);")}.items():
        routes += scene("small_forms", f"consumed_{name}", once, made, use, change)
    routes += scene("small_forms", "consumed_lent", once, (f"{made[0]}\n  int& kept = std::move(once).lend();", f"{made[1]}\n  let kept = once.lend();"),
                    ("int n = kept;", "let n = *kept;"), change)
    # By alias: its declaration and use, the class behind it is the same.
    held = ("class Held<lifetime a, T> { public: T&<a> at; Held(T&<a> at) : at(at) {} };\nclass Both<lifetime a, lifetime b> { public: int&<a> l; int&<b> r; Both(int&<a> l, int&<b> r) : l(l), r(r) {} };\n",
            "struct Held<'a, T> { at: &'a T }\nstruct Both<'a, 'b> { l: &'a i32, r: &'b i32 }\n")
    aliases = {
        "generic": ("using Number<lifetime a> = Held<a, int>;", "type Number<'a> = Held<'a, i32>;"),
        "alias_of_alias": ("using First<lifetime a> = Held<a, int>;\nusing Number<lifetime a> = First<a>;", "type First<'a> = Held<'a, i32>;\ntype Number<'a> = First<'a>;")}
    for name, alias in aliases.items():
        functions = tuple(held[i] + alias[i] + ("\nNumber<a> make_number<lifetime a>(int&<a> x) { return Number<a>(x); }", "\nfn make_number<'a>(x: &'a i32) -> Number<'a> { Number { at: x } }")[i] for i in (0, 1))
        for way, texts in {"local": ("Number<_> kept{num};", "let kept: Number = Number { at: &num };"),
                           "result": ("Number<_> kept = make_number(num);", "let kept = make_number(&num);")}.items():
            routes += scene("small_forms", f"{name}_{way}", functions, tuple(f"{make[i]}\n  {texts[i]}" for i in (0, 1)), ("int n = kept.at;", "let n = *kept.at;"), change)
    # An alias that swaps the lifetimes: which part of the result borrows which argument.
    flipped = tuple(held[i] + ("using Flip<lifetime x, lifetime y> = Both<y, x>;\nFlip<a, b> flip<lifetime a, lifetime b>(int&<a> l, int&<b> r) { return Flip<a, b>(r, l); }",
                               "type Flip<'x, 'y> = Both<'y, 'x>;\nfn flip<'a, 'b>(l: &'a i32, r: &'b i32) -> Flip<'a, 'b> { Both { l: r, r: l } }")[i] for i in (0, 1))
    for wrong in (False, True):
        part = "r" if wrong else "l"
        routes.append(library_call(f"flipped_{'same' if wrong else 'other'}_part", flipped, ("std.utility",), wrong, "flipped_other_part", (
            f"{make[0]}\n  int& kept = flip(num, more).{part};\n  num = 2;\n  int n = kept;", f"{make[1]}\n  let kept = flip(&num, &more).{part};\n  num = 2;\n  let n = *kept;"), "small_forms"))
        swapped = tuple(text.replace("Flip<a, b>(r, l)", "Flip<a, b>(l, r)").replace("l: r, r: l", "l, r") if wrong else text for text in flipped)
        routes.append(library_call(f"flipped_body_{'wrong' if wrong else 'right'}", swapped, ("std.utility",), wrong, "flipped_body_right", (
            f"{make[0]}\n  int n = flip(num, more).l;", f"{make[1]}\n  let n = *flip(&num, &more).l;"), "small_forms"))
    # A payload with two references: which one a function returns. As a pattern the field was once lost.
    for way, texts in {"direct": ("return x.$;", "x.$"), "local": ("int& r = x.$; return r;", "let r = x.$; r")}.items():
        for wrong in (False, True):
            inner = [text.replace("$", "r" if wrong else "l") for text in texts]
            functions = tuple(held[i] + (
                f"enum class Kind<lifetime a, lifetime b> {{ one(Both<a, b> x), two(Both<a, b> x) }};\nint&<a> pick<lifetime k, lifetime a, lifetime b>(Kind<a, b>&<k> kind) {{ "
                f"switch (kind) {{ case Kind::one(auto& x): {{ {inner[0]} }} case Kind::two(auto& x): {{ {inner[0]} }} }} }}",
                "enum Kind<'a, 'b> { One(Both<'a, 'b>), Two(Both<'a, 'b>) }\nfn pick<'k, 'a, 'b>(kind: &'k Kind<'a, 'b>) -> &'a i32 { "
                f"match kind {{ Kind::One(x) => {{ {inner[1]} }} Kind::Two(x) => {{ {inner[1]} }} }} }}")[i] for i in (0, 1))
            routes.append(library_call(f"payload_{way}_{'other' if wrong else 'named'}_field", functions, ("std.utility",), wrong, f"payload_{way}_named_field", (
                f"{make[0]}\n  Kind<_, _> kind = Kind<_, _>::one(Both<_, _>(num, more));\n  int n = pick(kind);",
                f"{make[1]}\n  let kind = Kind::One(Both {{ l: &num, r: &more }});\n  let n = *pick(&kind);"), "small_forms"))
    return tuple(routes)


# Types of the library that hold a view: its import, how it gets one, and how the view is read. Then the same in Rust.
VIEW_HOLDERS = {
    "vector": ("std.vector", "mut std::vector<std::string_view> c{}; c.push_back(text.view());", "c[0u64]",
               "let mut c: Vec<&str> = Vec::new(); c.push(&text);", "c[0]"),
    "array": ("std.array", "mut std::array<std::string_view, 2> c{}; c.at(0u64) = text.view();", "c[0u64]",
              "let mut c: [&str; 2] = [\"\"; 2]; c[0] = &text;", "c[0]"),
    "optional": ("std.optional", "std::optional<std::string_view> c{text.view()};", "c.value()",
                 "let c: Option<&str> = Some(&text);", "c.unwrap()"),
    "arena": ("std.memory", "mut auto made = std::try_make_arena<std::string_view>(4u64); mut auto c = std::move(made).value(); [[discard]] c.try_insert(text.view());",
              "c.get(0u64)", "let mut c: Vec<&str> = Vec::with_capacity(4); c.push(&text);", "c[0]"),
    "pool": ("std.memory", "mut auto made = std::try_make_pool<std::string_view>(4u64); mut auto c = std::move(made).value(); [[discard]] c.try_insert(text.view());",
             "c.get(0u64)", "let mut c: Vec<&str> = Vec::with_capacity(4); c.push(&text);", "c[0]"),
    "resource_vector": ("std.resource_vector", "std::process_resource heap{}; auto bound = unsafe { std::bind_resource(heap) }; "
                        "mut std::resource_vector<std::string_view, std::process_resource> c{bound}; c.push_back(text.view());", "c[0u64]",
                        "let mut c: Vec<&str> = Vec::new(); c.push(&text);", "c[0]"),
    "shared_ptr": ("std.memory", "auto c = std::make_shared<std::string_view>(text.view());", "(*c)", "let c: Rc<&str> = Rc::new(&text);", "(*c)"),
    "shared_clone": ("std.memory", "auto first = std::make_shared<std::string_view>(text.view()); auto c = first.clone();", "(*c)",
                     "let first: Rc<&str> = Rc::new(&text); let c = first.clone();", "(*c)"),
    "weak_ptr": ("std.memory", "auto first = std::make_shared<std::string_view>(text.view()); std::weak_ptr<std::string_view> weak = first.downgrade(); auto c = weak.lock();",
                 "(*c)", "let first: Rc<&str> = Rc::new(&text); let weak = Rc::downgrade(&first); let c = weak.upgrade().unwrap();", "(*c)"),
    "unordered_set": ("std.unordered_set", "mut std::unordered_set<std::string_view, Count> c{}; [[discard]] c.insert(text.view());", "(*c.begin())",
                      "let mut c: HashSet<&str> = HashSet::new(); c.insert(&text);", "(*c.iter().next().unwrap())"),
    "unordered_map": ("std.unordered_map", "mut std::unordered_map<int, std::string_view> c{}; c.insert(1, text.view());", "c.at(1)",
                      "let mut c: HashMap<i32, &str> = HashMap::new(); c.insert(1, &text);", "c[&1]"),
    "map": ("std.map", "mut std::map<int, std::string_view> c{}; c.insert(1, text.view());", "c.at(1)",
            "let mut c: BTreeMap<i32, &str> = BTreeMap::new(); c.insert(1, &text);", "c[&1]"),
}


def view_holders() -> tuple[Route, ...]:
    """A type of the library holds a view of a string, and the string changes. A view that was read out outlives the holder."""
    routes = []
    functions = ("struct Count { Count() = default; uint64_t operator()(std::string_view& v) { return v.size(); } };",
                 "use std::collections::{BTreeMap, HashMap, HashSet};\nuse std::rc::Rc;")
    text = 'mut std::string text = std::string("ab");', 'let mut text = String::from("ab");'
    change = 'text = std::string("cd");', 'text = String::from("cd");'
    for name, (needs, gti, get, rust, rust_get) in VIEW_HOLDERS.items():
        imports = tuple(sorted({"std.string", "std.string_view", "std.utility", needs, *(["std.resource"] if name == "resource_vector" else [])}))
        routes += scene("view_holders", f"{name}_read", functions, (f"{text[0]}\n  {gti}", f"{text[1]}\n  {rust}"),
                        (f"int n = int({get}.size()) - 1;", f"let n = {rust_get}.len() as i32 - 1;"), change, imports)
        routes += scene("view_holders", f"{name}_read_out", functions, (
            f"{text[0]}\n  mut std::string_view kept = \"x\";\n  {{ {gti} kept = {get}; }}",
            f"{text[1]}\n  let mut kept: &str = \"x\";\n  if kept.len() == 1 {{ {rust} kept = {rust_get}; }}"),
            ("int n = int(kept.size()) - 1;", "let n = kept.len() as i32 - 1;"), change, imports)
    return tuple(routes)


# What a closure gives back, and from where: the owner's declaration, its change and its move, the types of the parameter and of the
# result, how an owner `$` becomes a result, how the result `r` is read, and how it leaves a block. GTI first, then Rust.
CLOSURE_RESULTS = {
    "reference": (("mut int $ = 2;", "$ = 3;", "", "int&", "int&", "$", "r", "View<_>(r)"),
                  ("let mut $ = 2i32;", "$ = 3;", "", "&'a i32", "&'a i32", "&$", "*r", "View { value: r }")),
    "holder": (("mut int $ = 2;", "$ = 3;", "", "int&", "View<_>", "View<_>($)", "r.value", "r"),
               ("let mut $ = 2i32;", "$ = 3;", "", "&'a i32", "View<'a>", "View { value: &$ }", "*r.value", "r")),
    "view": (('mut std::string $ = std::string("ab");', '$ = std::string("cd");', "std::string taken = std::move($);", "std::string&",
              "std::string_view", "$.view()", "int(r.size())", "r"),
             ('let mut $ = String::from("ab");', '$ = String::from("cd");', "let taken = $;", "&'a String", "&'a str", "$.as_str()",
              "r.len() as i32", "r")),
}
# How the closure `l` is called with `g`, giving `r`: more functions, then the statements. `RESULT` is the type of the closure's result
# and `PARAMETER` that of its parameter. A way that GTI refuses for every closure with such a result says so in `rust_borrow_judged.json`.
CLOSURE_WAYS = {
    "direct": (("", "RESULT r = l(g);"), ("", "let r = l(&g);")),
    "twice": (("", "RESULT first = l(g); RESULT r = l(g); int both = FIRST;"), ("", "let first = l(&g); let r = l(&g); let both = FIRST;")),
    "nested": (("", "auto outer = [&l](PARAMETER x) -> RESULT { return l(x); }; RESULT r = outer(g);"),
               ("", "let outer = pass(|x| l(x)); let r = outer(&g);")),
    "move_only_function": (("", "std::move_only_function<RESULT(PARAMETER)> f{l}; RESULT r = f(g);"),
                           ("", "let f: Box<dyn for<'a> Fn(PARAMETER) -> RESULT + '_> = Box::new(&l); let r = f(&g);")),
    "function_ref": (("", "std::function_ref<RESULT(PARAMETER)> f{l}; RESULT r = f(g);"),
                     ("", "let f: &dyn for<'a> Fn(PARAMETER) -> RESULT = &l; let r = f(&g);")),
}


OWN_CLOSURE = ("class Own {\n  mut int n;\npublic:\n  Own(int n) : n(n) {}\n  int go(int& g) mut { auto l = [&this](int& x) -> int& { return this.n; }; int& r = l(g); @ }\n};",
               "struct Own { n: i32 }\nimpl Own { fn go(&mut self, g: &i32) -> i32 { let l = |_x: &i32| &self.n; let r = l(g); @ } }")
GO = ("mut int g = 2; mut Own own{2}; int n = own.go(g);", "let mut g = 2i32; let mut own = Own { n: 2 }; let n = own.go(&g);")
# Name: the functions, or the two pairs of functions, and the bodies that are right and wrong.
OTHER_CLOSURE_RESULTS = {
    "field_of_captured": (("class Own { public: mut int n; Own(int n) : n(n) {} };", "struct Own { n: i32 }"), tuple(
        (f"mut int g = 2; mut Own own{{2}}; auto l = [&own](int& x) -> int& {{ return own.n; }}; int& r = l(g); {gti}",
         f"let mut g = 2i32; let mut own = Own {{ n: 2 }}; let l = |_x: &i32| &own.n; let r = l(&g); {rust}")
        for gti, rust in (("int n = r - 1; own.n = 3;", "let n = *r - 1; own.n = 3;"), ("own.n = 3; int n = r - 1;", "own.n = 3; let n = *r - 1;")))),
    "field_of_this": (tuple((OWN_CLOSURE[0].replace("@", gti), OWN_CLOSURE[1].replace("@", rust)) for gti, rust in (
        ("int n = r - 1; this.n = 3; return n;", "let n = *r - 1; self.n = 3; n"), ("this.n = 3; return r - 1;", "self.n = 3; *r - 1"))), (GO, GO)),
    "argument_in_list": (("", ""), tuple(
        ("mut int g = 2; mut int k = 2; std::move_only_function<int&(int&)> one{[](int& x) -> int& { return x; }}; "
         f"mut std::vector<std::move_only_function<int&(int&)>> all{{}}; all.push_back(std::move(one)); int& r = all[0u64](g); {name} = 3; int n = r - 1;",
         f"let mut g = 2i32; let mut k = 2i32; let mut all: Vec<Box<dyn Fn(&i32) -> &i32>> = Vec::new(); all.push(Box::new(|x| x)); let r = all[0](&g); {name} = 3; let n = *r - 1;")
        for name in "kg")),
    "kept_in_loop": (("", ""), tuple(
        (f"mut int g = 2; mut int k = 2; mut int n = 1; mut View<_> keep{{g}}; mut int i = 0;\n  while (i < 2) {{ {gti} auto l = [&k](int& x) -> int& {{ return k; }}; "
         "keep = View<_>(l(g)); n = keep.value - 1; i += 1; }",
         f"let mut g = 2i32; let mut k = 2i32; let mut n = 1; let mut keep = View {{ value: &g }}; let mut i = 0;\n  while i < 2 {{ {rust} let l = |_x: &i32| &k; "
         "keep = View { value: l(&g) }; n = *keep.value - 1; i += 1; }")
        for gti, rust in (("k = 2;", "k = 2;"), ("k = 2; n = keep.value - 1;", "k = 2; n = *keep.value - 1;")))),
}
LEND = "struct Lend<'a> { k: &'a mut i32 }\nimpl<'a> Lend<'a> { fn call<'s>(&'s mut self, _x: &mut i32) -> &'s mut i32 { self.k } }"
LENT = ("mut int g = 2; mut int k = 2; mut auto l = [mut &k](mut int& x) -> mut int& { return k; };",
        "let mut g = 2i32; let mut k = 2i32; let mut l = Lend { k: &mut k };")
COPIED = "struct Copied { k: i32 }\nimpl Copied { fn call<'s>(&'s self, _x: &i32) -> &'s i32 { &self.k } }"
CLOSURE_STORAGE_RESULTS = {
    "mut_owner_changed": (("", LEND), tuple((f"{LENT[0]} mut int& r = l(g); {gti} int n = k - 1;", f"{LENT[1]} let r = l.call(&mut g); {rust} let n = k - 1;")
                                            for gti, rust in (("r = 4; k = 2;", "*r = 4; k = 2;"), ("k = 2; r = 4;", "k = 2; *r = 4;")))),
    "mut_two_results": (("", LEND), (
        (f"{LENT[0]} mut int& r = l(g); r = 4; mut int& s = l(g); s = 2; int n = k - 1;", f"{LENT[1]} let r = l.call(&mut g); *r = 4; let s = l.call(&mut g); *s = 2; let n = k - 1;"),
        (f"{LENT[0]} mut int& r = l(g); mut int& s = l(g); s = 2; r = 2; int n = k - 1;",
         f"{LENT[1]} let r = l.call(&mut g); let s = l.call(&mut g); *s = 2; *r = 2; let n = k - 1;"))),
    "copy_outlived": (("", COPIED), (
        ("mut int g = 2; mut int k = 2; auto l = [k](int& x) -> int& { return k; }; mut View<_> keep{g}; { int j = 2; keep = View<_>(l(j)); } int n = keep.value - 1;",
         "let mut g = 2i32; let mut k = 2i32; let l = Copied { k }; let mut keep = View { value: &g }; { let j = 2; keep = View { value: l.call(&j) }; } let n = *keep.value - 1;"),
        ("mut int g = 2; mut int k = 2; mut View<_> keep{g}; { auto l = [k](int& x) -> int& { return k; }; keep = View<_>(l(g)); } int n = keep.value - 1;",
         "let mut g = 2i32; let mut k = 2i32; let mut keep = View { value: &g }; { let l = Copied { k }; keep = View { value: l.call(&g) }; } let n = *keep.value - 1;"))),
}


def two_ends(shape: str, name: str, functions, bodies, imports) -> list[Route]:
    """A right program and a wrong one that differ in little. `functions` may be one pair for both or one for each."""
    each = functions if isinstance(functions[0], tuple) else (functions, functions)
    return [variant(name + ("_wrong" if wrong else ""), T(*each[wrong]), NONE, T(*bodies[wrong]), Pair("n", "n"), None, repeatable=False,
                    inner=True, never=wrong, owners=("int",), holders=ONE, imports=imports, twin=f"{shape}.{name}" if wrong else "")
            for wrong in (False, True)]


def closure_results() -> tuple[Route, ...]:
    """A closure gives back what it captured by reference, what a view that it copied points to, or its argument.

    Its type shows neither. Each wrong program has a twin in which the other owner changes or ends.
    """
    routes, typed = [], {}

    def add(name: str, functions: tuple[str, str], bodies: tuple[tuple[str, str], tuple[str, str]], imports) -> None:
        routes.extend(two_ends("closure_results", name, functions, bodies, imports))

    for kind, texts in CLOSURE_RESULTS.items():
        pass_ = f"fn pass<F: for<'a> Fn({texts[1][3]}) -> {texts[1][4]}>(f: F) -> F {{ f }}\n"
        for source in ("captured", "copied_view", "argument", "no_parameter"):
            if source == "copied_view" and kind != "view":
                continue
            own, other = ("g", "k") if source == "argument" else ("k", "g")
            for way, forms in CLOSURE_WAYS.items():
                if source == "no_parameter" and way != "direct" or source == "copied_view" and way not in ("direct", "nested"):
                    continue
                closures = (
                    {"captured": f"auto l = [&k]({texts[0][3]} x) -> {texts[0][4]} {{ return {texts[0][5].replace('$', 'k')}; }};",
                     "copied_view": "std::string_view seen_ = k.view(); auto l = [seen_](std::string& x) -> std::string_view { return seen_; };",
                     "argument": f"auto l = [&k]({texts[0][3]} x) -> {texts[0][4]} {{ return {texts[0][5].replace('$', 'x')}; }};",
                     "no_parameter": f"auto l = [&k]() -> {texts[0][4]} {{ return {texts[0][5].replace('$', 'k')}; }};"}[source],
                    {"captured": f"let l = |_x: {texts[1][3].replace(chr(39) + 'a ', '')}| {texts[1][5].replace('$', 'k')};",
                     "copied_view": "let seen_: &str = &k; let l = move |_x: &String| seen_;",
                     "argument": f"let kept = &k; let l = pass(|x| {{ let _ = kept; {texts[1][5].replace('&$', 'x').replace('$', 'x')} }});",
                     "no_parameter": f"let l = || {texts[1][5].replace('$', 'k')};"}[source])
                calls = []
                for at in (0, 1):
                    call = forms[at][1].replace("RESULT", texts[at][4]).replace("PARAMETER", texts[at][3])
                    call = call.replace("FIRST", re.sub(r"\br\b", "first", texts[at][6]))
                    calls.append(call.replace("l(g)", "l()").replace("l(&g)", "l()") if source == "no_parameter" else call)
                # Only the nested closure of the Rust side has to say that its result is its argument's.
                if way == "nested" and source != "argument":
                    calls[1] = f"let outer = |x: {texts[1][3].replace(chr(39) + 'a ', '')}| l(x); let r = outer(&g);"
                imports = ("std.functional", "std.string", "std.string_view", "std.utility")
                if way in ("move_only_function", "function_ref"):
                    typed.setdefault((kind, way), {})[source] = closures, calls
                    if source != "argument":
                        continue
                functions = "", pass_
                owners = [" ".join(texts[at][0].replace("$", name) for name in ("k", "g")) for at in (0, 1)]
                use = [("int", "let")[at] + f" n = {texts[at][6]} - 1;" for at in (0, 1)]

                def flat(steps) -> tuple[tuple[str, str], tuple[str, str]]:
                    return tuple(tuple("\n  ".join((owners[at], closures[at], calls[at], *order(at))) for at in (0, 1)) for order in steps)
                change = {name: [texts[at][1].replace("$", name) for at in (0, 1)] for name in (own, other)}
                add(f"{kind}_{source}_{way}_changed", functions,
                    flat((lambda at: (use[at], change[own][at]), lambda at: (change[own][at], use[at]))), imports)
                if source != "no_parameter":
                    add(f"{kind}_{source}_{way}_which", functions,
                        flat((lambda at: (change[other][at], use[at]), lambda at: (change[own][at], use[at]))), imports)
                if texts[0][2]:
                    move = [texts[at][2].replace("$", own) for at in (0, 1)]
                    add(f"{kind}_{source}_{way}_moved", functions,
                        flat((lambda at: (use[at], move[at]), lambda at: (move[at], use[at]))), imports)
                # The result leaves the block of one owner: of the one that it does not point to, or of its own.
                bodies = []
                for inside in (other, own):
                    outside = other if inside == own else own
                    parts = []
                    for at in (0, 1):
                        first = texts[at][0].replace("$", outside)
                        empty = texts[at][5].replace("$", outside)
                        start = ("mut View<_> keep{" + outside + "};" if kind != "view" else f"mut std::string_view keep = {empty};") if at == 0 else (
                            f"let mut keep = View {{ value: &{outside} }};" if kind != "view" else f"let mut keep = {empty};")
                        read = {"reference": ("keep.value", "*keep.value"), "holder": ("keep.value", "*keep.value"),
                                "view": ("int(keep.size())", "keep.len() as i32")}[kind][at]
                        # Without a parameter, `r` would be refused as a reference to a temporary, so the call is written in place.
                        result = re.sub(r"\br\b", "l()", texts[at][7]) if source == "no_parameter" else texts[at][7]
                        parts.append("\n  ".join((
                            first, start, "{", "  " + texts[at][0].replace("$", inside), "  " + closures[at],
                            *(["  " + calls[at]] if source != "no_parameter" else []), f"  keep = {result};", "}", ("int", "let")[at] + f" n = {read} - 1;")))
                    bodies.append(tuple(parts))
                add(f"{kind}_{source}_{way}_ended", functions, tuple(bodies), imports)
    # A function type ties the result to the argument, so a closure that gives back its capture does not fit.
    for (kind, way), sources in typed.items():
        texts = CLOSURE_RESULTS[kind]
        owners = [" ".join(texts[at][0].replace("$", name) for name in ("k", "g")) for at in (0, 1)]
        add(f"{kind}_{way}_type", ("", f"fn pass<F: for<'a> Fn({texts[1][3]}) -> {texts[1][4]}>(f: F) -> F {{ f }}\n"),
            tuple(tuple("\n  ".join((owners[at], sources[source][0][at], sources["argument"][1][at], ("int", "let")[at] + f" n = {texts[at][6]} - 1;"))
                        for at in (0, 1)) for source in ("argument", "captured")),
            ("std.functional", "std.string", "std.string_view", "std.utility"))
    for name, (functions, bodies) in OTHER_CLOSURE_RESULTS.items():
        add(name, functions, bodies, ("std.functional", "std.utility", "std.vector"))
    return tuple(routes)


def closure_storage_results() -> tuple[Route, ...]:
    """A closure gives back a part of itself, or what it borrows with `mut`. Rust allows neither, so its side is a struct with a method."""
    return tuple(route for name, (functions, bodies) in CLOSURE_STORAGE_RESULTS.items()
                 for route in two_ends("closure_storage_results", name, functions, bodies, ("std.utility",)))


FORMS = Group(
    "Forms that were only written by hand before. A closure that the library calls is `FnMut` over the same parameters; the Rust function "
    "with the library's name does less, but has the same signature. A GTI closure has no written lifetimes, so the checker infers that one may keep an element; Rust's needs a "
    "function that names the lifetime, here `keep`.",
    (Shape("library_calls_closure", library_calls_closure()), Shape("closure_over_storage", closure_over_storage()),
     Shape("two_interfaces", interfaces("two")), Shape("chain_interfaces", interfaces("chain")), Shape("interface_sinks", interface_sinks()),
     Shape("conformance", conformance()), Shape("disjoint_halves", disjoint_halves()), Shape("small_forms", small_forms()),
     Shape("each_field", each_field(), approximate="Rust has no loop over fields, so each step is written out"),
     Shape("view_holders", view_holders()), Shape("closure_results", closure_results()),
     Shape("closure_storage_results", closure_storage_results(), approximate="a closure that lends what it owns, or a `mut` capture, is a struct with a method in Rust")))


# The form of the object that holds the borrows, against everything that is done with it. Each
# checker error of this kind was found with a second field: a list beside a reference, several
# owners, two fields with one lifetime.
# Each field is its kind and its lifetime. "same" uses a class with two lifetimes as `H<a, a>`.
HOLDER_FORMS = {
    "one": (("ref", "a"),), "two": (("ref", "a"), ("ref", "b")), "two_one_lifetime": (("ref", "a"), ("ref", "a")),
    "two_same": (("ref", "a"), ("ref", "b")), "three": (("ref", "a"), ("ref", "b"), ("ref", "c")),
    "three_two_lifetimes": (("ref", "a"), ("ref", "a"), ("ref", "b")),
    "mut_mut": (("mut", "a"), ("mut", "b")), "mut_mut_one_lifetime": (("mut", "a"), ("mut", "a")),
    "mut_shared": (("mut", "a"), ("ref", "b")), "shared_mut": (("ref", "a"), ("mut", "b")),
    "view_beside": (("view", "a"), ("ref", "b")), "view_behind": (("ref", "a"), ("view", "b")),
    "views_beside": (("views", "a"), ("ref", "b")), "views_behind": (("ref", "a"), ("views", "b")),
    "views_one_lifetime": (("ref", "a"), ("views", "a"))}
HOLDER_WRAPS = ("plain", "nested", "base", "payload", "element")
# How the program gets at the part, or what else it does with the object.
HOLDER_WAYS = ("member", "method", "mut_method", "function", "elided_function", "temporary", "by_value",
               "closure_reference", "closure_value", "holder_built", "holder_passed", "holder_moved")
HOLDER_PARTS = ("own", "first", "last")
HOLDER_KEEPS = ("local", "pushed", "assigned", "field")
HOLDER_EVENTS = ("none", "ended", "moved", "own_changed", "first_owner", "last_owner")
HOLDER_WHOLE = "holder_built", "holder_passed", "holder_moved"  # these keep the object itself
HOLDER_CLOSURES = "closure_reference", "closure_value"


class HolderProgram:
    """One object of a form, one way to use it, and what happens while the result is in use."""

    def __init__(self, form: str, wrap: str, way: str, part: str, keep: str):
        self.form, self.wrap, self.way, self.part, self.keep = form, wrap, way, part, keep
        self.fields = HOLDER_FORMS[form]
        self.names = "first", "second", "third"
        self.owners = "abc"[:len(self.fields)]
        self.lifetimes = list(dict.fromkeys(lifetime for _, lifetime in self.fields))
        self.at = 0 if part == "first" else len(self.fields) - 1
        self.kind = "own" if part == "own" else self.fields[self.at][0]
        self.text = self.kind in ("view", "views")
        # Rules from before the switch refuse two spellings, and a base class with a text and a
        # reference in every spelling. A nested part with a text is made first and moved in. A
        # single view beside a reference is made from its owner, in the constructor.
        self.whole_part = wrap == "nested" and any(kind in ("view", "views") for kind, _ in self.fields)

    def possible(self) -> bool:
        whole = self.way in HOLDER_WHOLE
        if whole and self.part != "own" or whole and self.keep in ("assigned", "field") or self.way in HOLDER_CLOSURES and self.keep != "local":
            return False
        if self.wrap == "element" and self.way in ("temporary", "by_value", *HOLDER_WHOLE):
            return False
        if self.wrap == "payload" and self.way in ("member", "method", "mut_method"):
            return False
        if self.part == "last" and len(self.fields) == 1:
            return False
        if self.way == "mut_method" and self.kind not in ("own", "mut"):
            return False
        # Without a written lifetime the result belongs to the object.
        return self.way != "elided_function" or self.kind in ("own", "mut")

    def of_object(self) -> bool:
        """The result borrows the object itself. A `mut` field can only be read through it."""
        return self.way not in HOLDER_WHOLE + ("closure_value",) and (
            self.kind == "own" or self.way == "closure_reference" or self.kind == "mut" and self.way != "by_value")

    def happens(self, event: str) -> bool:
        objects = self.way not in ("temporary", "by_value", "closure_value", *HOLDER_WHOLE)
        if event == "none":  # the statement or the call alone ends the object
            return self.way in ("temporary", "by_value") and self.of_object()
        if self.way in ("temporary", "by_value") and self.of_object():
            return False
        if event == "ended":
            return objects and self.keep != "local"
        if event == "own_changed":
            return objects and self.wrap != "payload"
        return objects if event == "moved" else event != "last_owner" or len(self.fields) > 1

    def wrong(self, event: str) -> bool:
        # An element is reached by a call, which borrows the whole list.
        place = self.way == "member" and self.wrap != "element"
        if place and self.kind == "own":
            return event in ("ended", "moved", "own_changed")
        if place and self.kind == "mut":
            # The place behind the reference outlives the object, but the only way to it moves.
            if event in ("ended", "moved", "own_changed"):
                return event == "moved"
        elif self.of_object() or self.way in HOLDER_WHOLE + ("closure_value",):
            return True
        if event in ("none", "ended", "moved", "own_changed"):
            return False
        lifetimes = ["a" if self.form == "two_same" else lifetime for _, lifetime in self.fields]
        return lifetimes[0 if event == "first_owner" else -1] == lifetimes[self.at]

    def usual(self) -> str:
        """An event that makes the program wrong."""
        return next(e for e in ("none", "moved", "first_owner", "last_owner") if self.happens(e) and self.wrong(e))

    def functions(self, at: int, inside_statement: bool) -> str:
        def kind(name: str, lifetime: str, argument: bool = False) -> str:
            if name == "view" and argument and at == 0:
                return f"std::string&<{lifetime}>"
            if name == "views" and argument:
                name = "view"
            return {"ref": ("int&<$>", "&'$ i32"), "mut": ("mut int&<$>", "&'$ mut i32"), "view": ("std::string_view<$>", "&'$ str"),
                    "views": ("mut std::vector<std::string_view<$>>", "Vec<&'$ str>")}[name][at].replace("$", lifetime)
        binders = (f"<{', '.join('lifetime ' + one for one in self.lifetimes)}>", f"<{', '.join(chr(39) + one for one in self.lifetimes)}>")[at]
        used = (f"<{', '.join(self.lifetimes)}>", binders)[at]
        named = list(zip(self.names, self.fields))
        inside = "In" if self.wrap in ("nested", "base", "payload") else "H"
        into = {"nested": ("in.", "inner."), "base": ("", "inner.")}.get(self.wrap, ("", ""))[at]
        field = self.names[self.at] if self.kind != "own" else "own"
        path = (field + ("[0u64]", "[0]")[at] if self.kind == "views" else field)
        # The accessor's type: a stored reference keeps its own lifetime.
        stored = self.kind not in ("own", "mut")
        lifetime = self.fields[self.at][1] if self.kind != "own" else ""
        gives = kind("view" if self.text else "ref", lifetime) if stored else ("int&", "&i32")[at]

        def value(of: str, owned: bool = False) -> str:
            text = f"{of}.{path}"
            return text if at == 0 or stored or owned and self.kind == "mut" else f"&*{text}" if self.kind == "mut" else f"&{text}"
        if at == 0:
            made = ", ".join(f"{name}({name}{'.view()' if k == 'view' else ''})" for name, (k, _) in named if k != "views")
            fills = " ".join(f"this.{name}.push_back({name});" for name, (k, _) in named if k == "views")
            takes = ", ".join(f"{kind(k, one, True)} {name}" for name, (k, one) in named)
            method = f"{gives} part() {{ return {value('this.' + into.rstrip('.') if into else 'this')}; }}" if self.way in ("method", "temporary", "closure_reference", "closure_value") and self.wrap != "payload" else ""
            if self.way == "mut_method":
                method = f"mut int& part() mut {{ return {value('this.' + into.rstrip('.') if into else 'this')}; }}"
            own = method if inside == "H" else ""
            text = (f"class {inside}{binders} {{ public: {' '.join(kind(k, one) + ' ' + name + ('{}' if k == 'views' else '') + ';' for name, (k, one) in named)} "
                    f"mut int own = 4; {inside}({takes}) : {made} {{ {fills} }} {own} }};\n")
            names = ", ".join(name for name, _ in named)
            if self.whole_part:
                text += f"class H{binders} {{ public: mut In{used} in; H(In{used} x) : in(std::move(x)) {{}} {method} }};\n"
            elif self.wrap == "nested":
                text += f"class H{binders} {{ public: mut In{used} in; H({takes}) : in(In{used}({names})) {{}} {method} }};\n"
            elif self.wrap == "base":
                text += f"class H{binders} : public In{used} {{ public: H({takes}) : In{used}({names}) {{}} {method} }};\n"
            elif self.wrap == "payload":
                text += f"enum class H{binders} {{ one(In{used} x), two(In{used} x) }};\n"
        else:
            takes = ", ".join(f"{name}: {kind(k, one, True)}" for name, (k, one) in named)
            gives_all = ", ".join(f"{name}: vec![{name}]" if k == "views" else name for name, (k, _) in named) + ", own: 4"
            text = f"struct {inside}{binders} {{ {' '.join(name + ': ' + kind(k, one) + ',' for name, (k, one) in named)} own: i32 }}\n"
            made = f"{inside} {{ {gives_all} }}"
            method = ""
            if self.way in ("method", "temporary", "closure_reference", "closure_value") and self.wrap != "payload":
                method = f"fn part(&self) -> {gives} {{ {value('self.' + into.rstrip('.') if into else 'self')} }}"
            elif self.way == "mut_method":
                method = f"fn part(&mut self) -> &mut i32 {{ &mut {'*' if self.kind == 'mut' else ''}self.{into}{path} }}"
            if self.wrap in ("nested", "base"):
                text += f"struct H{binders} {{ inner: In{used} }}\n"
                made = f"H {{ inner: {made} }}"
            elif self.wrap == "payload":
                text += f"enum H{binders} {{ One(In{used}), Two(In{used}) }}\n"
                made = f"H::One({made})"
            text += f"impl{binders} H{used} {{ fn new({takes}) -> Self {{ {made} }} {method} }}\n"
        # Functions beside the class.
        same = self.form == "two_same"
        shown = {one: "a" if same else one for one in self.lifetimes}
        few = list(dict.fromkeys(shown.values()))
        binder = ", ".join(("lifetime " + one, "'" + one)[at] for one in few)
        types = f"H<{', '.join((one, chr(39) + one)[at] for one in shown.values())}>"
        ordered = (" requires " + " && ".join(f"outlives<{one}, k>" for one in few), "")[at]
        ordered = "" if at == 0 else ordered
        if same or self.way in ("temporary", "holder_built"):
            arguments = ", ".join((f"{kind(k, shown[one], True)} {name}", f"{name}: {kind(k, shown[one], True)}")[at] for name, (k, one) in named)
            names = ", ".join(self.names[:len(self.fields)])
            build = (f"{types}::one(In{types[1:]}({names}))" if self.wrap == "payload"
                     else f"{types}(In{types[1:]}({names}))" if self.whole_part else f"{types}({names})")
            text += (f"{types} build<{binder}>({arguments}) {{ return {build}; }}\n", f"fn build<{binder}>({arguments}) -> {types} {{ H::new({names}) }}\n")[at]

        def body(of: str, owned: bool) -> str:
            if self.wrap == "payload":
                x = value("x", owned)
                return (f"switch ({of}) {{ case H::one(auto& x): {{ return {x}; }} case H::two(auto& x): {{ return {x}; }} }}",
                        f"match {of} {{ H::One(x) => {{ {x} }} H::Two(x) => {{ {x} }} }}")[at]
            x = value(f"{of}.{into}".rstrip("."), owned)
            return (f"return {x};", x)[at]
        if self.way == "function" or self.wrap == "payload" and self.way in ("temporary", *HOLDER_CLOSURES):
            result = gives.replace(lifetime, shown[lifetime]) if stored and lifetime in shown and same else gives
            result = result if stored else ("int&<k>", "&'k i32")[at]
            text += (f"{result} get<lifetime k, {binder}>({types}&<k> h) {{ {body('h', False)} }}\n",
                     f"fn get<'k, {binder}>(h: &'k {types}) -> {result} {{ {body('h', False)} }}\n")[at]
        elif self.way == "elided_function":
            text += (f"int& get(H<{', '.join('_' for _ in self.lifetimes)}>& h) {{ {body('h', False)} }}\n",
                     f"fn get<'k, {binder}>(h: &'k {types}) -> &'k i32 {{ {body('h', False)} }}\n")[at]
        elif self.way == "by_value" and not inside_statement:
            owned = kind("view" if self.text else "ref", shown[lifetime] if lifetime else few[0])
            text += (f"{owned} get<{binder}>({types} h) {{ {body('h', True)} }}\n", f"fn get<{binder}>(h: {types}) -> {owned} {{ {body('h', True)} }}\n")[at]
        elif self.way == "holder_passed":
            text += (f"{types} pass<{binder}>({types} h) {{ return h; }}\n", f"fn pass<{binder}>(h: {types}) -> {types} {{ h }}\n")[at]
        if self.keep != "local" and self.way not in HOLDER_WHOLE:
            item = (("int&<a>", "std::string_view<a>"), ("&'a i32", "&'a str"))[at][self.text]
            text += (f"class V<lifetime a> {{ public: {item} value; V({item} value) : value(value) {{}} }};\n", f"#[derive(Clone, Copy)]\nstruct V<'a> {{ value: {item} }}\n")[at]
            if self.keep == "field":
                text += ("class Box<lifetime a> { public: mut V<a> item; Box(V<a> item) : item(item) {} };\n", "struct Holder<'a> { item: V<'a> }\n")[at]
        return text

    def body(self, at: int, event: str, late: bool) -> str:
        unnamed = f"H<{', '.join('_' for _ in self.lifetimes)}>"
        kinds = [k for k, _ in self.fields]
        texts = [k in ("view", "views") for k in kinds]
        start = " ".join((f'mut std::string {name} = std::string("ab");' if text else f"mut int {name} = 1;",
                          f'let mut {name} = String::from("ab");' if text else f"let mut {name} = 1;")[at] for name, text in zip(self.owners, texts))
        lends = ", ".join((f"{name}.view()" if k == "views" else name, f"&{'mut ' if k == 'mut' else ''}{name}")[at]
                          for name, text, k in zip(self.owners, texts, kinds))
        built = self.form == "two_same" or self.way in ("temporary", "holder_built")
        inner = f"{unnamed}::one(In{unnamed[1:]}({lends}))" if self.wrap == "payload" else (
            f"{unnamed}(In{unnamed[1:]}({lends}))" if self.whole_part else f"{unnamed}({lends})")
        made = f"build({lends})" if built else (inner, f"H::new({lends})")[at]
        obj, h = (f"mut {unnamed} h = {made};", f"let mut h = {made};")[at], "h"
        if self.wrap == "element":
            obj = (f"mut std::vector<{unnamed}> h{{}}; h.push_back({made});", f"let mut h = vec![{made}];")[at]
            h = ("h[0u64]", "h[0]")[at]
        into = {"nested": ("in.", "inner."), "base": ("", "inner.")}.get(self.wrap, ("", ""))[at]
        field = into + (self.names[self.at] if self.kind != "own" else "own") + (("[0u64]", "[0]")[at] if self.kind == "views" else "")
        lend = {"own": "&", "mut": "&*"}.get(self.kind, "") if at else ""
        reads = lambda x: (f"int({x}.size())" if self.text else x, f"{x}.len() as i32" if self.text else f"*{x}")[at]
        got = {"member": f"{lend}{h}.{field}", "method": f"{h}.part()", "mut_method": f"{h}.part()",
               "function": f"get({'&' if at else ''}{h})", "elided_function": f"get({'&' if at else ''}{h})",
               "temporary": f"{made}.part()", "by_value": ("get(std::move(h))", "get(h)")[at]}.get(self.way, "")
        if self.wrap == "payload" and self.way == "temporary":
            got = f"get({'&' if at else ''}{made})"
        if self.way in ("temporary", "holder_built"):
            obj = ""
        before = ""
        if self.way in HOLDER_CLOSURES:
            call = f"get({'&' if at else ''}h)" if self.wrap == "payload" else f"{h}.part()"
            capture = "&h" if self.way == "closure_reference" else "h = std::move(h)"
            keep = (f"auto act = [{capture}]() -> int {{ return {reads(call)}; }};", f"let act = {'move ' if self.way == 'closure_value' else ''}|| -> i32 {{ {reads(call)} }};")[at]
            read = "act()"
        elif self.way in HOLDER_WHOLE:
            got = {"holder_built": made, "holder_passed": ("pass(std::move(h))", "pass(h)")[at], "holder_moved": ("std::move(h)", "h")[at]}[self.way]
            if self.wrap == "payload":
                read = lambda g: (f"seen({g})", f"seen(&{g})")[at]
            else:
                read = lambda g: f"{g}.{into}own"
            if self.keep == "pushed":
                before, keep = (f"mut std::vector<{unnamed}> all{{}};", "let mut all = Vec::new();")[at], (f"all.push_back({got});", f"all.push({got});")[at]
                read = read(("all[0u64]", "all[0]")[at])
            else:
                keep, read = (f"{unnamed} g = {got};", f"let g = {got};")[at], read("g")
        else:
            made_v = (f"V<_>({got})", f"V {{ value: {got} }}")[at]
            near = ('V<_>("zz")', 'V { value: "zz" }')[at] if self.text else ("V<_>(q)", "V { value: &q }")[at]
            before, keep, read = {
                "local": ("", (f"{'std::string_view<_>' if self.text else 'int&'} r = {got};", f"let r = {got};")[at], reads("r")),
                "pushed": (("mut std::vector<V<_>> out{};", "let mut out = Vec::new();")[at], (f"out.push_back({made_v});", f"out.push({made_v});")[at], reads(("out[0u64].value", "out[0].value")[at])),
                "assigned": ((f"mut V<_> v = {near};", f"let mut v = {near};")[at], f"v = {made_v};", reads("v.value")),
                "field": ((f"mut Box<_> box = Box<_>({near});", f"let mut held = Holder {{ item: {near} }};")[at], f"{('box', 'held')[at]}.item = {made_v};", reads(f"{('box', 'held')[at]}.item.value"))}[self.keep]
        if event == "none" and late:  # the result is used before the object is gone
            if self.way == "by_value":
                got = got.replace(("get(std::move(h))", "get(h)")[at], (f"h.{field}", f"&{'*' if self.kind == 'mut' else ''}h.{field}")[at])
                if self.wrap == "payload":
                    return ""
            return f"{start} {obj} " + (f"int m = {reads(got)}; return m;", f"let m = {reads(got)}; m")[at]
        first, last = 0, len(self.fields) - 1
        change = lambda i: f"{self.owners[i]} = " + (('std::string("zz")', 'String::from("zz")')[at] if texts[i] else "7") + ";"
        happens = {"none": "", "ended": "", "moved": ("auto moved = std::move(h);", "let moved = h;")[at], "own_changed": f"{h}.{into}own = 5;",
                   "first_owner": change(first), "last_owner": change(last)}[event]
        opens, closes = ("{ ", " }") if event == "ended" else ("", "")
        use = (f"m = m + {read};", f"m += {read};")[at]
        end = ("return m;", "m")[at]
        parts = (f"{obj} {keep} {use} {happens}" if late else f"{obj} {keep} {happens}")
        return f"{start} {('int q = 1; mut int m = 0;', 'let q = 1; let mut m = 0;')[at]} {before} {opens}{parts}{closes} {'' if late else use} {end}"

    def route(self, event: str, late: bool) -> Route:
        texts = []
        for at in (0, 1):
            functions = self.functions(at, late and event == "none")
            if self.way in HOLDER_WHOLE and self.wrap == "payload":
                names, first = f"H<{', '.join('_' for _ in self.lifetimes)}>", "x.own"
                functions += (f"int seen({names}& h) {{ switch (h) {{ case H::one(auto& x): {{ return x.own; }} case H::two(auto& x): {{ return x.own; }} }} }}\n",
                              "fn seen(h: &H) -> i32 { match h { H::One(x) => x.own, H::Two(x) => x.own } }\n")[at]
            body = self.body(at, event, late)
            texts.append(functions + (f"int run() {{ {body} }}\n", f"fn run() -> i32 {{ {body} }}\n")[at])
        base = f"{self.form}_{self.wrap}_{self.way}_{self.part}_{self.keep}"
        route = declared(f"{base}_{event}_{'after' if late else 'before'}", tuple(texts), ("int n = run();", "let n = run();"), ("", ""),
                         not late and self.wrong(event), f"{base}_{self.usual()}_after", "holder_form")
        return replace(route, imports=("std.string", "std.string_view", "std.utility", "std.vector"))


def holder_combinations() -> list[tuple[str, ...]]:
    """Every pair of choices, every triple of form, way and part, and every triple of way, part and event."""
    dimensions = (tuple(HOLDER_FORMS), HOLDER_WRAPS, HOLDER_WAYS, HOLDER_PARTS, HOLDER_KEEPS, HOLDER_EVENTS)
    groups = [*combinations(range(6), 2), (0, 2, 3), (2, 3, 5)]
    possible = []
    for chosen in product(*dimensions):
        program = HolderProgram(*chosen[:5])
        if program.possible() and program.happens(chosen[5]) and not (chosen[5] == "none" and chosen[1:3] == ("payload", "by_value")):
            possible.append((chosen, frozenset((group, tuple(chosen[i] for i in group)) for group in groups)))
    # A fixed order that is not the order of the lists, so that the later dimensions vary too.
    possible.sort(key=lambda entry: zlib.crc32("/".join(entry[0]).encode()))
    left, taken = set().union(*(covers for _, covers in possible)), []
    for least in (12, 8, 5, 3, 2, 1):
        for chosen, covers in possible:
            if len(covers & left) >= least:
                taken.append(chosen)
                left -= covers
    return sorted(taken)


def holder_forms() -> tuple[Route, ...]:
    routes = {}
    for *chosen, event in holder_combinations():
        program = HolderProgram(*chosen)
        for one in dict.fromkeys((event, program.usual())):
            for late in (False, True):
                route = program.route(one, late)
                routes[route.name] = route
    return tuple(routes.values())


HOLDER = Group(
    "What a class, an enum or a list holds, against each way to use it: two and three references, one or two "
    "lifetimes, `mut` and shared mixed, a view or a list of views beside a reference.",
    (Shape("holder_form", holder_forms()),))


# Forms that no pair contained -------------------------------------------------------------
# A program borrows, changes the owner and uses the borrow. In the right one the use comes before the change.
FORM_NUM = ("struct V<lifetime a> { int&<a> value; V(int&<a> value) : value(value) {} };\n"
            "class Num {\npublic:\n  mut int n = 1;\n  Num() = default;\n  mut int& slot() mut { return this.n; }\n};\n",
            "#[derive(Clone, Copy)]\nstruct V<'a> { value: &'a i32 }\nstruct Num { n: i32 }\n"
            "impl Num { fn new() -> Self { Num { n: 1 } } fn slot(&mut self) -> &mut i32 { &mut self.n } }\n")
FORM_IN_GO = ("import std.async;\n", "use std::future::Future;\nasync fn yield_now() {}\nfn run_task<F: Future<Output = i32>>(_f: F) -> i32 { 1 }\n")
PairOf = tuple[str, str]


def form(shape: str, name: str, functions, right: PairOf, wrong: PairOf, imports: tuple[str, ...], task: bool = False,
         concurrent: bool = False, wrong_options: dict | None = None) -> list[Route]:
    """Two programs whose function `run` has these statements and gives back `m`, which is 1 at the end."""
    each = functions if isinstance(functions[0], tuple) else (functions, functions)
    texts = []
    for (gti, rust), steps in zip(each, (right, wrong)):
        if task:
            gti = (f"{FORM_IN_GO[0]}{gti}async int go() {{ mut Num x{{}}; mut int m = 0; {steps[0]} return m; }}\n"
                   "int run() { return std::async::run(go()); }\n")
            rust = (f"{FORM_IN_GO[1]}{rust}async fn go() -> i32 {{ let mut x = Num::new(); let mut m = 0; {steps[1]} m }}\n"
                    "fn run() -> i32 { run_task(go()) }\n")
        else:
            gti = f"{gti}int run() {{ mut Num x{{}}; mut int m = 0; {steps[0]} return m; }}\n"
            rust = f"{rust}fn run() -> i32 {{ let mut x = Num::new(); let mut m = 0; {steps[1]} m }}\n"
        texts.append((gti, rust))
    made = two_ends(shape, name, tuple(texts), (("int n = run();", "let n = run();"),) * 2, imports)
    return [replace(made[0], concurrent=concurrent), replace(made[1], concurrent=concurrent, **(wrong_options or {}))]


def ordered(shape: str, name: str, functions, start: PairOf, change: PairOf, use: PairOf, imports: tuple[str, ...], **options) -> list[Route]:
    right, wrong = (tuple(" ".join(texts) for texts in zip(*steps)) for steps in ((start, use, change), (start, change, use)))
    return form(shape, name, functions, right, wrong, imports, **options)


# A body with its own fault. `$` stands for what each side does between the borrow and the end.
FORM_BODY = (("mut int y = 1; int& r = y; int k = r; y = 2;", "let mut y = 1; let r = &y; let k = *r; y = 2;"),
             ("mut int y = 1; int& r = y; y = 2; int k = r;", "let mut y = 1; let r = &y; y = 2; let k = *r;"))


def in_bodies(shape: str, name: str, functions: PairOf, steps: PairOf, imports: tuple[str, ...], **options) -> list[Route]:
    """The fault is in a function, at `@BODY@`, which leaves its result in `k`."""
    each = tuple(tuple(text.replace("@BODY@", body) for text, body in zip(functions, bodies)) for bodies in FORM_BODY)
    return form(shape, name, each, steps, steps, imports, **options)


FORMATS = {
    "specialized": lambda type_, value: (
        f"class std::formatter<{type_}> {{\npublic:\n  formatter() = default;\n  expected<void, std::format_errc> format({type_.replace('<_>', '')}& x, "
        f"mut std::string& output, std::format_spec& spec) {{\n    {value}\n    std::formatter<int> number{{}};\n    return number.format(k, output, spec);\n  }}\n}};\n"),
    "protocol": lambda type_, value: (
        f"for concept std::formatting<{type_}> {{\n  expected<void, std::format_errc> format({type_.replace('<_>', '')}& x, "
        f"mut std::string& output, std::format_spec& spec) {{\n    {value}\n    return std::try_runtime_format_to(output, \"{{}}\", k);\n  }}\n}};\n")}
TEXT_SIZE = ("import std.format;\nimport std.string;\nint size(std::string& text) { return int(text.size()); }\n",
         "use std::fmt::{self, Write};\nfn size(text: &String) -> i32 { text.len() as i32 }\n")
SHOW = ("std::string show<T>(T& x) requires std::formattable<T> { return std::runtime_format(\"{}\", x); }\n",
        "fn show<T: fmt::Display>(x: &T) -> String { format!(\"{}\", x) }\n")
# How a text comes from `$`, by the statements and the value.
SHOW_WAYS = {
    "format": ('std::string t = std::format("{}", $);', 'let mut t = format!("{}", $);'),
    "runtime": ('std::string t = std::runtime_format("{}", $);', 'let mut t = format!("{}", $);'),
    "generic": ("std::string t = show($);", "let mut t = show(&$);"),
    "output": ('mut std::string t = std::string(""); auto done = std::try_runtime_format_to(t, "{}", $);',
               'let mut t = String::new(); let done = write!(t, "{}", $);')}


def shown(type_: str, value: tuple[str, str], kind: str) -> tuple[str, str]:
    rust = type_.replace("<_>", "<'_>")
    return (FORMATS[kind](type_, value[0]), f"impl fmt::Display for {rust} {{ fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {{ let x = self; "
            f"{value[1]} write!(f, \"{{}}\", k) }} }}\n")


def formatted() -> tuple[Route, ...]:
    routes, imports = [], ()
    head = tuple(a + b for a, b in zip(TEXT_SIZE, FORM_NUM))
    for kind in FORMATS:
        both = tuple("".join(parts) for parts in zip(head, shown("V<_>", ("int k = x.value;", "let k = *x.value;"), kind),
                                                      shown("Num", ("int k = x.n;", "let k = x.n;"), kind), SHOW))
        for way, (gti, rust) in SHOW_WAYS.items():
            def text(gti_value: str, rust_value: str, use: bool = True) -> tuple[str, str]:
                return gti.replace("$", gti_value) + use * " m = m + size(t);", rust.replace("$", rust_value) + use * " m += size(&t);"
            name = f"{kind}_{way}"
            routes += ordered("formatted", f"{name}_view", both, ("V<_> v = V<_>(x.n);", "let v = V { value: &x.n };"), ("x.n = 200;", "x.n = 200;"),
                              text("v", "v"), imports)
            routes += ordered("formatted", f"{name}_reference", both, ("Num& r = x;", "let r = &x;"), ("x.n = 200;", "x.n = 200;"), text("r", "*r"), imports)
            routes += ordered("formatted", f"{name}_moved", both, ("V<_> v = V<_>(x.n);", "let v = V { value: &x.n };"),
                              ("Num y = std::move(x);", "let y = x;"), text("v", "v"), imports)
            # Formatting reads the object, which a `mut` borrow of its part forbids.
            routes += ordered("formatted", f"{name}_read", both, ("mut int& r = x.slot();", "let r = x.slot();"), text("x", "x"), ("r = 1;", "*r = 1;"), imports)
            # The text is new, so nothing of the object stays borrowed.
            made = tuple(" ".join(parts) for parts in zip(("V<_> v = V<_>(x.n);", "let v = V { value: &x.n };"), text("v", "v", False)))
            routes += form("formatted", f"{name}_result", both,
                           (f"{made[0]} x.n = 200; m = m + size(t);", f"{made[1]} x.n = 200; m += size(&t);"),
                           (f"{made[0].replace('std::string t', 'mut std::string t').replace('mut mut', 'mut')} std::string_view s = t.view(); t = std::string(\"abc\"); m = m + int(s.size());",
                            f"{made[1]} let s = t.as_str(); t = String::from(\"abc\"); m += s.len() as i32;"), imports)
        inside = tuple("".join(parts) for parts in zip(head, shown("Num", ("@BODY@", "@BODY@"), kind)))
        for way in ("format", "output"):
            gti, rust = (text.replace("$", "x") for text in SHOW_WAYS[way])
            routes += in_bodies("formatted", f"{kind}_{way}_body", inside, (f"{gti} m = m + size(t);", f"{rust} m += size(&t);"), imports)
    # What is written to may not be borrowed.
    gti, rust = (text.partition("; ") for text in SHOW_WAYS["output"])
    both = tuple("".join(parts) for parts in zip(head, shown("Num", ("int k = x.n;", "let k = x.n;"), "protocol")))
    routes += ordered("formatted", "into_borrowed", both,
                      ('mut std::string t = std::string("a"); std::string_view s = t.view();', 'let mut t = String::from("a"); let s = t.as_str();'),
                      (gti[2].replace("$", "x"), rust[2].replace("$", "x")), ("m = m + int(s.size());", "m += s.len() as i32;"), imports)
    return tuple(routes)


HASH_USES = "import std.functional;\nimport std.unordered_map;\nimport std.unordered_set;\n", (
    "use std::collections::{HashMap, HashSet, hash_map::DefaultHasher};\nuse std::hash::{Hash, Hasher};\n"
    "fn hash_of<T: Hash>(x: &T) -> i32 { let mut h = DefaultHasher::new(); x.hash(&mut h); if h.finish() > 0 { 1 } else { 2 } }\n")


def key(hash_: tuple[str, str], same: tuple[str, str], kind: str) -> tuple[str, str]:
    """`Key`, which the program hashes and compares itself."""
    method = {"specialized": f"class std::hash<Key> {{\npublic:\n  hash() = default;\n  std::size_t operator()(Key& x) {{ {hash_[0]} return std::size_t(k); }}\n}};\n",
              "protocol": f"for concept std::hashing<Key> {{\n  std::size_t hash(Key& x) {{ {hash_[0]} return std::size_t(k); }}\n}};\n"}[kind]
    return (f"struct Key {{\n  mut int n;\n  Key(int n) : n(n) {{}}\n  bool operator==(Key& other) {{ {same[0]} return k == other.n; }}\n"
            f"  bool operator!=(Key& other) {{ return this.n != other.n; }}\n}};\n{method}",
            "struct Key { n: i32 }\n"
            f"impl PartialEq for Key {{ fn eq(&self, other: &Self) -> bool {{ {same[1]} k == other.n }} }}\nimpl Eq for Key {{}}\n"
            f"impl Hash for Key {{ fn hash<H: Hasher>(&self, state: &mut H) {{ let x = self; {hash_[1]} k.hash(state); }} }}\n")


HASH_KEY, SAME_KEY = ("int k = x.n;", "let k = x.n;"), ("int k = this.n;", "let k = self.n;")


def hashed() -> tuple[Route, ...]:
    routes = []
    for kind in ("specialized", "protocol"):
        policy = ", std::hash<Key>" if kind == "specialized" else ""
        call = "int(std::hash<Key>()($))" if kind == "specialized" else "int(std::hashing<Key>::hash($))"
        table = (f"mut std::unordered_map<Key, int{policy}> map{{}}; map.insert_or_assign(Key(1), 1); mut Key q = Key(1);",
                 "let mut map = HashMap::new(); map.insert(Key { n: 1 }, 1); let mut q = Key { n: 1 };")
        group = (f"mut std::unordered_set<Key{policy}> set{{}}; set.insert(Key(1)); mut Key q = Key(1);",
                 "let mut set = HashSet::new(); set.insert(Key { n: 1 }); let mut q = Key { n: 1 };")

        def declares(hash_=HASH_KEY, same=SAME_KEY) -> tuple[str, str]:
            return tuple("".join(parts) for parts in zip(HASH_USES, FORM_NUM, key(hash_, same, kind)))
        both, lookup = declares(), (f"{table[0]} int& r = map.at(q);", f"{table[1]} let r = &map[&q];")
        used = ("m = m + r;", "m += *r;")

        def begins(gti: str, rust: str) -> tuple[str, str]:
            return f"mut Key q = Key(1); {gti}", f"let mut q = Key {{ n: 1 }}; {rust}"
        direct = f"m = m + {call.replace('$', 'r')};", "m += hash_of(r);"
        routes += ordered("hashed", f"{kind}_reference", both, begins("Key& r = q;", "let r = &q;"), ("q.n = 2;", "q.n = 2;"), direct, ())
        routes += ordered("hashed", f"{kind}_moved", both, begins("Key& r = q;", "let r = &q;"), ("Key other = std::move(q);", "let other = q;"), direct, ())
        routes += ordered("hashed", f"{kind}_read", both, begins("mut int& r = q.n;", "let r = &mut q.n;"),
                          (f"m = m + {call.replace('$', 'q')};", "m += hash_of(&q);"), ("r = 1;", "*r = 1;"), ())
        for event, change in {"inserted": ("map.insert_or_assign(Key(2), 5);", "map.insert(Key { n: 2 }, 5);"), "cleared": ("map.clear();", "map.clear();"),
                              "moved": ("auto other = std::move(map);", "let other = map;")}.items():
            routes += ordered("hashed", f"{kind}_lookup_{event}", both, lookup, change, used, ())
        # A lookup reads the key only during the call.
        change = "q.n = 2;", "q.n = 2;"
        routes += form("hashed", f"{kind}_lookup_key", both, tuple(" ".join(parts) for parts in zip(lookup, change, used)),
                       tuple(" ".join(parts) for parts in zip(lookup, ("map.clear();", "map.clear();"), used)), ())
        for name, where in (("hash", dict(hash_=("@BODY@",) * 2)), ("equal", dict(same=("@BODY@",) * 2))):
            inside = declares(**where)
            routes += in_bodies("hashed", f"{kind}_{name}_body", inside, (f"{table[0]} m = m + map.at(q);", f"{table[1]} m += map[&q];"), ())
            routes += in_bodies("hashed", f"{kind}_{name}_body_in_set", inside, (f"{group[0]} m = m + (set.contains(q) ? 1 : 5);",
                                                                               f"{group[1]} m += if set.contains(&q) {{ 1 }} else {{ 5 }};"), ())
    return tuple(routes)


# What the initializer of a variable runs: declarations, then the value. The fault is in what it calls.
INITIALIZES = {
    "function": ("int made() { @BODY@ return k; }\n", "made()", "fn made() -> i32 { @BODY@ k }\n", "made()"),
    "callee": ("int inner() { @BODY@ return k; }\nint made() { return inner(); }\n", "made()",
               "fn inner() -> i32 { @BODY@ k }\nfn made() -> i32 { inner() }\n", "made()"),
    "closure": ("", "[]() -> int { @BODY@ return k; }()", "", "(|| { @BODY@ k })()"),
    "constructor": ("class Made {\npublic:\n  mut int n = 0;\n  Made() { @BODY@ this.n = k; }\n};\n", "Made().n",
                    "struct Made { n: i32 }\nimpl Made { fn new() -> Self { let mut own = Made { n: 0 }; @BODY@ own.n = k; own } }\n", "Made::new().n"),
    "method": ("class Made {\npublic:\n  Made() = default;\n  int get() { @BODY@ return k; }\n};\n", "Made().get()",
               "struct Made {}\nimpl Made { fn get(&self) -> i32 { @BODY@ k } }\n", "Made {}.get()"),
    "static_method": ("class Made {\npublic:\n  static int get() { @BODY@ return k; }\n};\n", "Made::get()",
                      "struct Made {}\nimpl Made { fn get() -> i32 { @BODY@ k } }\n", "Made::get()"),
    "generic": ("T made<T>(T x) { @BODY@ return x; }\n", "made(1)", "fn made<T>(x: T) -> T { @BODY@ x }\n", "made(1)"),
    "destructor": ("class Ends {\npublic:\n  Ends() = default;\n  ~Ends() { @BODY@ }\n};\nint made() { Ends e{}; return 1; }\n", "made()",
                   "struct Ends {}\nimpl Drop for Ends { fn drop(&mut self) { @BODY@ } }\nfn made() -> i32 { let _e = Ends {}; 1 }\n", "made()")}
# The variable with the initializer `$`, and its value.
INITIALIZED = {
    "global": ("int total = $;\n", "total", "static TOTAL: LazyLock<i32> = LazyLock::new(|| $);\n", "*TOTAL"),
    "changeable": ("mut int total = $;\n", "total", "static TOTAL: LazyLock<i32> = LazyLock::new(|| $);\n", "*TOTAL"),
    "static_member": ("class Holds {\npublic:\n  static int total = $;\n};\n", "Holds::total", "static TOTAL: LazyLock<i32> = LazyLock::new(|| $);\n", "*TOTAL"),
    "per_thread": ("thread_local int total = $;\n", "total", "thread_local! { static TOTAL: i32 = $; }\n", "TOTAL.with(|t| *t)"),
    "local_per_thread": ("int whole() { thread_local int total = $; return total; }\n", "whole()",
                         "fn whole() -> i32 { thread_local! { static TOTAL: i32 = $; } TOTAL.with(|t| *t) }\n", "whole()")}
PICKED = ("std::string_view<a> pick<lifetime a>(std::string_view<a> v) { return v; }\nstd::string name = std::string(\"a\");\n",
          "fn pick<'a>(v: &'a str) -> &'a str { v }\nstatic NAME: LazyLock<String> = LazyLock::new(|| String::from(\"a\"));\n")


def initialized() -> tuple[Route, ...]:
    routes, uses = [], ("", "use std::sync::LazyLock;\n")
    for where, (gti, value, rust, rust_value) in INITIALIZED.items():
        for what, (functions, call, rust_functions, rust_call) in INITIALIZES.items():
            routes += in_bodies("initializer_calls", f"{where}_{what}", tuple("".join(parts) for parts in zip(
                uses, FORM_NUM, (functions, rust_functions), (gti.replace("$", call), rust.replace("$", rust_call)))),
                (f"m = m + {value};", f"m += {rust_value};"), (), concurrent="per_thread" in where)
    # The variable keeps a text. Only one that lives as long as the program is right.
    ends = 'pick(std::string("a").view())', 'pick(&String::from("a"))'
    for name, right in {"literal": ('pick("a")', 'pick("a")'), "other_global": ("pick(name.view())", "pick(&NAME)"),
                        "nested": ("pick(pick(name.view()))", "pick(pick(&NAME))")}.items():
        each = tuple(tuple("".join(parts) for parts in zip(uses, FORM_NUM, PICKED, (
            f"std::string_view<static> kept = {value[0]};\n", f"static KEPT: LazyLock<&'static str> = LazyLock::new(|| {value[1]});\n"))) for value in (right, ends))
        steps = "m = m + int(kept.size());", "m += KEPT.len() as i32;"
        routes += form("initializer_calls", f"text_{name}", each, steps, steps, ())
    # `made` gives back what a local owns.
    gives = tuple((f"std::string_view<static> made() {{ {body[0]} }}\nstd::string_view<static> kept = made();\n",
                   f"fn made() -> &'static str {{ {body[1]} }}\nstatic KEPT: LazyLock<&'static str> = LazyLock::new(|| made());\n") for body in (
        ("return name.view();", "&NAME"), ('std::string own = std::string("a"); return own.view();', 'let own = String::from("a"); &own')))
    routes += form("initializer_calls", "text_returned", tuple(tuple("".join(parts) for parts in zip(uses, FORM_NUM, PICKED, one)) for one in gives),
                   ("m = m + int(kept.size());", "m += KEPT.len() as i32;"), ("m = m + int(kept.size());", "m += KEPT.len() as i32;"), ())
    return tuple(routes)


# C calls a function with an argument. A pointer has no lifetime in either language, and a text lives during the call.
C_KINDS = {
    "pointer": ("using Look = (const int*) -> void;\nextern \"C\" { void now(Look f, const int* p); }\n",
                "const int* p", "mut int y = 0; unsafe { y = *p; }", "unsafe { now(look, &x.n); }",
                "unsafe extern \"C\" { fn now(f: extern \"C\" fn(*const i32), p: *const i32); }\n",
                "extern \"C\" ", "p: *const i32", "let mut y = 0; unsafe { y = *p; }", "unsafe { now(look, &x.n); }"),
    "text": ("using Look = (std::string_view) -> void;\nextern \"C\" { void now(Look f, std::string_view t); }\n",
             "std::string_view t", "mut int y = int(t.size());", "unsafe { now(look, \"a\"); }",
             "fn now(f: for<'x> fn(&'x str), t: &str) { f(t) }\n", "", "t: &str", "let mut y = t.len() as i32;", "now(look, \"a\");")}


def native_arguments() -> tuple[Route, ...]:
    routes, uses = [], ("import std.string;\n", "use std::sync::{Mutex, atomic::{AtomicI32, Ordering}};\nstatic TOTAL: AtomicI32 = AtomicI32::new(0);\n")
    head = tuple("".join(parts) for parts in zip(uses, FORM_NUM, ("mut int total = 0;\n", "")))
    for kind, (native, parameter, reads, call, rust_native, linkage, rust_parameter, rust_reads, rust_call) in C_KINDS.items():
        for name, right, wrong in (
                ("local", ("int& r = y; total = r; y = 2;", "let r = &y; TOTAL.store(*r, Ordering::Relaxed); y = 2;"),
                 ("int& r = y; y = 2; total = r;", "let r = &y; y = 2; TOTAL.store(*r, Ordering::Relaxed);")),
                ("object", ("V<_> v = V<_>(y); total = v.value; y = 2;", "let v = V { value: &y }; TOTAL.store(*v.value, Ordering::Relaxed); y = 2;"),
                 ("V<_> v = V<_>(y); y = 2; total = v.value;", "let v = V { value: &y }; y = 2; TOTAL.store(*v.value, Ordering::Relaxed);")),
                ("exclusive", ("mut int& r = y; r = 3; total = y;", "let r = &mut y; *r = 3; TOTAL.store(y, Ordering::Relaxed);"),
                 ("mut int& r = y; total = y; r = 3;", "let r = &mut y; TOTAL.store(y, Ordering::Relaxed); *r = 3;"))):
            each = tuple((f"{head[0]}{native}void look({parameter}) {{ {reads} {body[0]} }}\n",
                          f"{head[1]}{rust_native}{linkage}fn look({rust_parameter}) {{ {rust_reads} {body[1]} }}\n") for body in (right, wrong))
            routes += form("native_argument", f"{kind}_{name}", each, (f"{call} m = m + 1;", f"{rust_call} m += 1;"), (f"{call} m = m + 1;", f"{rust_call} m += 1;"), ())
    native, _, _, _, rust_native, *_ = C_KINDS["text"]
    counts = ("void look(std::string_view t) { total = int(t.size()); }\n", "fn look(t: &str) { TOTAL.store(t.len() as i32, Ordering::Relaxed); }\n")
    both = f"{head[0]}{native}{counts[0]}", f"{head[1]}{rust_native}{counts[1]}"
    given = ("unsafe { now(look, v); } m = m + 1;", "now(look, v); m += 1;")
    own = 'mut std::string s = std::string("a"); std::string_view v = s.view();', 'let mut s = String::from("a"); let v = s.as_str();'
    for event, change in {"changed": ('s = std::string("bc");', 's = String::from("bc");'), "moved": ("std::string other = std::move(s);", "let other = s;")}.items():
        routes += ordered("native_argument", f"given_text_{event}", both, own, change, given, ())
    # The callback keeps the text. It is right only if the type promises a text that always lives.
    keeps = "mut std::string_view<static> kept = \"a\";\n", "static KEPT: Mutex<&'static str> = Mutex::new(\"a\");\n"
    always = native.replace("std::string_view", "std::string_view<static>"), "fn now(f: fn(&'static str), t: &'static str) { f(t) }\n"
    body = "void look(std::string_view<static> t) { kept = t; }\n", "fn look(t: &'static str) { *KEPT.lock().unwrap() = t; }\n"
    call = 'unsafe { now(look, "a"); } m = m + 1;', 'now(look, "a"); m += 1;'
    routes += form("native_argument", "text_kept", ((head[0] + keeps[0] + always[0] + body[0], head[1] + keeps[1] + always[1] + body[1]),
                                                    (head[0] + keeps[0] + native + body[0], head[1] + keeps[1] + rust_native + body[1])), call, call, (),
                   wrong_options=dict(unrelated=True))
    # A global that the callback changes. The Rust program passes it along.
    state = (f"{head[0]}{native}{counts[0]}", f"{head[1]}fn now(s: &mut i32, f: for<'x> fn(&mut i32, &'x str), t: &str) {{ f(s, t) }}\n"
             "fn look(s: &mut i32, t: &str) { *s = t.len() as i32; }\n")
    for name, start, use in (("reference", ("int& r = total;", "let mut total = 0; let r = &total;"), ("m = m + 1 + r;", "m += 1 + *r;")),
                             ("object", ("V<_> r = V<_>(total);", "let mut total = 0; let r = V { value: &total };"), ("m = m + 1 + r.value;", "m += 1 + *r.value;"))):
        routes += ordered("native_argument", f"changes_global_{name}", state, start, ('unsafe { now(look, "ab"); }', 'now(&mut total, look, "ab");'), use, ())
    return tuple(routes)


TOOLS = (
    "async bool more(int& n) { await std::async::yield_now(); return n < 1; }\n"
    "async V<a> next<lifetime a>(int&<a> n) { await std::async::yield_now(); return V<_>(n); }\nbool small(V v) { return v.value < 1; }\n"
    "class Tools {\npublic:\n  Tools() = default;\n  static async int look(int& n) { await std::async::yield_now(); return n; }\n"
    "  static async int fill(mut int& n) { await std::async::yield_now(); n = 1; return n; }\n"
    "  static async V<a> make<lifetime a>(int&<a> n) { await std::async::yield_now(); return V<_>(n); }\n"
    "  static async T same<T>(T value) { await std::async::yield_now(); return value; }\n"
    "  async T method<T>(T value) { await std::async::yield_now(); return value; }\n};\n"
    "async T echo<T>(T value) { await std::async::yield_now(); return value; }\nasync int counts<T>(T& value) { await std::async::yield_now(); return 1; }\n"
    "class Box<T> {\npublic:\n  mut T item;\n  Box(mut T item) : item(std::move(item)) {}\n  async T& get() { await std::async::yield_now(); return this.item; }\n"
    "  async int set(T value) mut { await std::async::yield_now(); this.item = value; return 0; }\n};\n",
    "async fn more(n: &i32) -> bool { yield_now().await; *n < 1 }\nasync fn next<'a>(n: &'a i32) -> V<'a> { yield_now().await; V { value: n } }\n"
    "fn small(v: V) -> bool { *v.value < 1 }\nstruct Tools {}\nimpl Tools {\n  async fn look(n: &i32) -> i32 { yield_now().await; *n }\n"
    "  async fn fill(n: &mut i32) -> i32 { yield_now().await; *n = 1; *n }\n  async fn make<'a>(n: &'a i32) -> V<'a> { yield_now().await; V { value: n } }\n"
    "  async fn same<T>(value: T) -> T { yield_now().await; value }\n  async fn method<T>(&self, value: T) -> T { yield_now().await; value }\n}\n"
    "async fn echo<T>(value: T) -> T { yield_now().await; value }\nasync fn counts<T>(_value: &T) -> i32 { yield_now().await; 1 }\n"
    "struct Holds<T> { item: T }\nimpl<T> Holds<T> {\n  async fn get(&self) -> &T { yield_now().await; &self.item }\n"
    "  async fn set(&mut self, value: T) -> i32 { yield_now().await; self.item = value; 0 }\n}\n")
CONDITIONS = {
    "while": ("while ($) { x.n = 6; }", "while $ { x.n = 6; }"), "for": ("for (mut int i = 0; $; ++i) { x.n = 6; }", "loop { if !$ { break; } x.n = 6; }"),
    "if": ("if ($) { x.n = 6; }", "if $ { x.n = 6; }"), "both": ("while (m < 0 || $) { x.n = 6; }", "while m < 0 || $ { x.n = 6; }")}
ASKS = {"argument": ("await more(x.n)", "more(&x.n).await"), "object": ("small(await next(x.n))", "small(next(&x.n).await)")}
SETS = "x.n = 2;", "x.n = 2;"


def async_conditions() -> tuple[Route, ...]:
    routes, both = [], tuple(a + b for a, b in zip(FORM_NUM, TOOLS))
    for loop, (gti, rust) in CONDITIONS.items():
        for ask, (value, rust_value) in ASKS.items():
            change = gti.replace("$", value), rust.replace("$", rust_value)
            routes += ordered("async_condition", f"{loop}_{ask}_changes", both, ("int& r = x.n;", "let r = &x.n;"), change, ("m = m + r;", "m += *r;"), (), task=True)
            # The condition only reads, which a `mut` borrow forbids.
            reads = gti.replace("x.n = 6;", "m = 9;").replace("$", value), rust.replace("x.n = 6;", "m = 9;").replace("$", rust_value)
            routes += ordered("async_condition", f"{loop}_{ask}_reads", both, ("mut int& r = x.n;", "let r = &mut x.n;"), reads,
                              ("r = 1; m = m + r;", "*r = 1; m += *r;"), (), task=True)
    # A borrow from an earlier step is still there when the next step changes the owner.
    loop = ("mut std::vector<V<_>> out{}; mut int i = 0; while (await more(i)) { out.push_back(V<_>(x.n)); ! i = i + 1; } m = m + out[0u64].value;",
            "let mut out = Vec::new(); let mut i = 0; while more(&i).await { out.push(V { value: &x.n }); ! i = i + 1; } m += *out[0].value;")
    routes += form("async_condition", "kept_over_steps", both, tuple(text.replace(" !", "") + " x.n = 2;" for text in loop), tuple(text.replace("!", "x.n = 2;") for text in loop), (), task=True)
    return tuple(routes)


def static_and_generic_tasks() -> tuple[Route, ...]:
    routes, both = [], tuple(a + b for a, b in zip(FORM_NUM, TOOLS))
    # What the call gives keeps `x.n` borrowed: a task, or a value.
    for name, start, use in (
            ("static_task", ("auto t = Tools::look(x.n);", "let t = Tools::look(&x.n);"), ("m = m + await t;", "m += t.await;")),
            ("static_mut_task", ("auto t = Tools::fill(x.n);", "let t = Tools::fill(&mut x.n);"), ("m = m + await t;", "m += t.await;")),
            ("static_result", ("V<_> v = await Tools::make(x.n);", "let v = Tools::make(&x.n).await;"), ("m = m + v.value;", "m += *v.value;")),
            ("static_generic", ("V<_> v = await Tools::same(V<_>(x.n));", "let v = Tools::same(V { value: &x.n }).await;"), ("m = m + v.value;", "m += *v.value;")),
            ("generic_task", ("auto t = counts(x.n);", "let t = counts(&x.n);"), ("m = m + await t;", "m += t.await;")),
            ("generic_object_task", ("auto t = echo(V<_>(x.n));", "let t = echo(V { value: &x.n });"), ("V<_> v = await t; m = m + v.value;", "let v = t.await; m += *v.value;")),
            ("generic_result", ("V<_> v = await echo(V<_>(x.n));", "let v = echo(V { value: &x.n }).await;"), ("m = m + v.value;", "m += *v.value;")),
            ("generic_method", ("Tools tools{}; V<_> v = await tools.method(V<_>(x.n));", "let tools = Tools {}; let v = tools.method(V { value: &x.n }).await;"),
             ("m = m + v.value;", "m += *v.value;")),
            ("generic_class", ("mut Box<V<_>> box = Box<V<_>>(V<_>(x.n));", "let mut box_ = Holds { item: V { value: &x.n } };"),
             ("V<_>& v = await box.get(); m = m + v.value;", "let v = box_.get().await; m += *v.value;"))):
        routes += ordered("async_static_generic", name, both, start, SETS, use, (), task=True)
    box = "mut Box<int> box = Box<int>(1);", "let mut box_ = Holds { item: 1 };"
    for name, change in (("written", ("box.item = 2;", "box_.item = 2;")), ("other_task", ("[[discard]] await box.set(2);", "box_.set(2).await;"))):
        routes += ordered("async_static_generic", f"generic_reference_{name}", both, (f"{box[0]} int& r = await box.get();", f"{box[1]} let r = box_.get().await;"),
                          change, ("m = m + r;", "m += *r;"), (), task=True)
    body = "await std::async::yield_now();", "yield_now().await;"
    for name, functions, steps in (
            ("static_body", ("class Bad {\npublic:\n  static async int get() { @BODY@ return k; }\n};\n", "struct Bad {}\nimpl Bad { async fn get() -> i32 { @BODY@ k } }\n"),
             ("m = m + await Bad::get();", "m += Bad::get().await;")),
            ("generic_body", ("async T bad<T>(T value) { @BODY@ return value; }\n", "async fn bad<T>(value: T) -> T { @BODY@ value }\n"),
             ("m = m + await bad(1);", "m += bad(1).await;")),
            ("generic_method_body", ("class Bad<T> {\npublic:\n  mut T item;\n  Bad(mut T item) : item(std::move(item)) {}\n  async int get() { @BODY@ return k; }\n};\n",
                                     "struct Bad<T> { item: T }\nimpl<T> Bad<T> { async fn get(&self) -> i32 { @BODY@ k } }\n"),
             ("Bad<int> bad = Bad<int>(1); m = m + await bad.get();", "let bad = Bad { item: 1 }; m += bad.get().await;"))):
        waits = tuple(text.replace("@BODY@", f"{wait} @BODY@") for text, wait in zip(functions, body))
        routes += in_bodies("async_static_generic", name, tuple(a + b for a, b in zip(FORM_NUM, waits)), steps, (), task=True)
    return tuple(routes)


# Async functions that await themselves. GTI gives such a call an allocation of its own; Rust writes the box.
RECURSIVE = (
    "async int down(int& n, int d) { if (d == 0) { return n; } return await down(n, d - 1); }\n"
    "async int fill(mut int& n, int d) { if (d == 0) { n = 1; return n; } return await fill(n, d - 1); }\n"
    "async int seen(V v, int d) { if (d == 0) { return v.value; } return await seen(v, d - 1); }\n"
    "async int odd(int& n, int d);\nasync int even(int& n, int d) { if (d == 0) { return n; } return await odd(n, d - 1); }\n"
    "async int odd(int& n, int d) { if (d == 0) { return n; } return await even(n, d - 1); }\n"
    "class Tree {\npublic:\n  mut int n = 1;\n  Tree() = default;\n  async int walk(int d) { if (d == 0) { return this.n; } return await this.walk(d - 1); }\n};\n",
    "async fn down(n: &i32, d: i32) -> i32 { if d == 0 { return *n; } Box::pin(down(n, d - 1)).await }\n"
    "async fn fill(n: &mut i32, d: i32) -> i32 { if d == 0 { *n = 1; return *n; } Box::pin(fill(n, d - 1)).await }\n"
    "async fn seen(v: V<'_>, d: i32) -> i32 { if d == 0 { return *v.value; } Box::pin(seen(v, d - 1)).await }\n"
    "async fn even(n: &i32, d: i32) -> i32 { if d == 0 { return *n; } Box::pin(odd(n, d - 1)).await }\n"
    "async fn odd(n: &i32, d: i32) -> i32 { if d == 0 { return *n; } Box::pin(even(n, d - 1)).await }\n"
    "struct Tree { n: i32 }\nimpl Tree { async fn walk(&self, d: i32) -> i32 { if d == 0 { return self.n; } Box::pin(self.walk(d - 1)).await } }\n")


def recursive_tasks() -> tuple[Route, ...]:
    routes, both = [], tuple(a + b for a, b in zip(FORM_NUM, RECURSIVE))
    awaits = "m = m + await t;", "m += t.await;"
    for name, start, change in (
            ("argument", ("auto t = down(x.n, 2);", "let t = down(&x.n, 2);"), SETS),
            ("exclusive", ("auto t = fill(x.n, 2);", "let t = fill(&mut x.n, 2);"), ("m = m + x.n - 1;", "m += x.n - 1;")),
            ("object", ("auto t = seen(V<_>(x.n), 2);", "let t = seen(V { value: &x.n }, 2);"), SETS),
            ("two_functions", ("auto t = even(x.n, 3);", "let t = even(&x.n, 3);"), SETS),
            ("method", ("mut Tree tree{}; auto t = tree.walk(2);", "let mut tree = Tree { n: 1 }; let t = tree.walk(2);"), ("tree.n = 2;", "tree.n = 2;")),
            ("moved", ("auto t = down(x.n, 2);", "let t = down(&x.n, 2);"), ("Num y = std::move(x);", "let y = x;"))):
        routes += ordered("async_recursive", name, both, start, change, awaits, (), task=True)
    # The fault is in a step that another step of the same function waits for.
    call = "m = m + await steps(x.n, 2);", "m += steps(&mut x.n, 2).await;"
    for name, right, wrong in (
            ("reads_over_call", ("int& r = n; int k = r; int all = await steps(n, d - 1); return all + k - 1;",
                                 "let r = &*n; let k = *r; let all = Box::pin(steps(n, d - 1)).await; all + k - 1"),
             ("int& r = n; int all = await steps(n, d - 1); int k = r; return all + k - 1;",
              "let r = &*n; let all = Box::pin(steps(n, d - 1)).await; let k = *r; all + k - 1")),
            ("own_local", ("mut int own = 1; auto t = steps(own, d - 1); int all = await t; own = 2; return all;",
                           "let mut own = 1; let t = Box::pin(steps(&mut own, d - 1)); let all = t.await; own = 2; all"),
             ("mut int own = 1; auto t = steps(own, d - 1); own = 2; int all = await t; return all;",
              "let mut own = 1; let t = Box::pin(steps(&mut own, d - 1)); own = 2; let all = t.await; all")),
            ("two_at_once", ("auto t = steps(n, d - 1); int all = await t; auto u = steps(n, d - 1); return all + await u - 1;",
                             "let t = Box::pin(steps(n, d - 1)); let all = t.await; let u = Box::pin(steps(n, d - 1)); all + u.await - 1"),
             ("auto t = steps(n, d - 1); auto u = steps(n, d - 1); int all = await t; return all + await u - 1;",
              "let t = Box::pin(steps(n, d - 1)); let u = Box::pin(steps(n, d - 1)); let all = t.await; all + u.await - 1"))):
        each = tuple((f"{FORM_NUM[0]}async int steps(mut int& n, int d) {{ if (d == 0) {{ return n; }} {body[0]} }}\n",
                      f"{FORM_NUM[1]}async fn steps(n: &mut i32, d: i32) -> i32 {{ if d == 0 {{ return *n; }} {body[1]} }}\n") for body in (right, wrong))
        routes += form("async_recursive", name, each, call, call, (), task=True)
    # The result borrows from the argument of the first call, or from the last step's own variable.
    each = tuple((f"{FORM_NUM[0]}async V<a> pick<lifetime a>(int&<a> n, int d) {{ {body[0]} return await pick(n, d - 1); }}\n",
                  f"{FORM_NUM[1]}async fn pick<'a>(n: &'a i32, d: i32) -> V<'a> {{ {body[1]} Box::pin(pick(n, d - 1)).await }}\n") for body in (
        ("if (d == 0) { return V<_>(n); }", "if d == 0 { return V { value: n }; }"),
        ("int own = 1; if (d == 0) { return V<_>(own); }", "let own = 1; if d == 0 { return V { value: &own }; }")))
    take = "V<_> v = await pick(x.n, 2);", "let v = pick(&x.n, 2).await;"
    gives = "m = m + v.value;", "m += *v.value;"
    routes += form("async_recursive", "result", each, *((f"{take[0]} {gives[0]}", f"{take[1]} {gives[1]}"),) * 2, (), task=True)
    routes += ordered("async_recursive", "result_changed", each[0], take, SETS, gives, (), task=True)
    refers = (each[0][0].replace("async V<a>", "async int&<a>").replace("return V<_>(n)", "return n"),
              each[0][1].replace("-> V<'a>", "-> &'a i32").replace("V { value: n }", "n"))
    routes += ordered("async_recursive", "reference_changed", refers, ("int& v = await pick(x.n, 2);", "let v = pick(&x.n, 2).await;"), SETS, ("m = m + v;", "m += *v;"), (), task=True)
    return tuple(routes)


WORKERS = (
    "import std.thread;\nimport std.utility;\n"
    "class Reads<lifetime a> {\n  int&<a> at;\npublic:\n  Reads(int&<a> at) : at(at) {}\n  void operator()() { int now = this.at; }\n};\n"
    "class Writes<lifetime a> {\n  mut int&<a> at;\npublic:\n  Writes(mut int&<a> at) : at(at) {}\n  void operator()() mut { this.at = 1; }\n};\n"
    "class Pair {\npublic:\n  mut int a = 1;\n  mut int b = 1;\n  Pair() = default;\n};\n",
    "trait Work: Send { fn work(self); }\nstruct Reads<'a> { at: &'a i32 }\nimpl Work for Reads<'_> { fn work(self) { let _now = *self.at; } }\n"
    "struct Writes<'a> { at: &'a mut i32 }\nimpl Work for Writes<'_> { fn work(self) { *self.at = 1; } }\n"
    "struct Two { a: i32, b: i32 }\n"
    "fn one<A: Work>(a: A) { std::thread::scope(|s| { s.spawn(|| a.work()); }); }\n"
    "fn both<A: Work, B: Work>(a: A, b: B) { std::thread::scope(|s| { s.spawn(|| a.work()); s.spawn(|| b.work()); }); }\n")


def workers() -> tuple[Route, ...]:
    routes, both = [], tuple(a + b for a, b in zip(FORM_NUM, WORKERS))

    def joined(*tasks: str) -> tuple[str, str]:
        """`rx` is a worker that reads `x`, and `wx` one that writes to it."""
        gti = ", ".join(f"{'Reads' if task[0] == 'r' else 'Writes'}<_>({task[1:]})" for task in tasks)
        rust = ", ".join(f"Reads {{ at: &{task[1:]} }}" if task[0] == "r" else f"Writes {{ at: &mut {task[1:]} }}" for task in tasks)
        return f"auto done = std::parallel_invoke({gti});", f"{'one' if len(tasks) == 1 else 'both'}({rust});"
    owners, ends = ("mut Pair p{};", "let mut p = Two { a: 1, b: 1 };"), ("m = m + p.a;", "m += p.a;")

    def pair(name: str, right: tuple[str, str], wrong: tuple[str, str]) -> list[Route]:
        return form("workers", name, both, *(tuple(" ".join(parts) for parts in zip(owners, one, ends)) for one in (right, wrong)), (), concurrent=True)
    routes += pair("two_read", joined("rp.a", "rp.a"), joined("wp.a", "rp.a"))
    routes += pair("two_write", joined("wp.a", "wp.b"), joined("wp.a", "wp.a"))
    routes += pair("read_then_write", joined("rp.b", "wp.a"), joined("rp.a", "wp.a"))
    for name, start, change, use in (
            ("reference_over_scope", ("int& r = x.n;", "let r = &x.n;"), joined("wx.n"), ("m = m + r;", "m += *r;")),
            ("object_over_scope", ("V<_> v = V<_>(x.n);", "let v = V { value: &x.n };"), joined("wx.n"), ("m = m + v.value;", "m += *v.value;")),
            ("exclusive_over_scope", ("mut int& r = x.n;", "let r = &mut x.n;"), joined("rx.n"), ("r = 1; m = m + 1;", "*r = 1; m += 1;")),
            ("exclusive_beside_scope", ("mut int& r = x.n;", "let r = &mut x.n;"), joined("rx.n", "rx.n"), ("r = 1; m = m + 1;", "*r = 1; m += 1;")),
            ("task_kept", ("Reads<_> work = Reads<_>(x.n);", "let work = Reads { at: &x.n };"), SETS,
             ("auto done = std::parallel_invoke(std::move(work)); m = m + 1;", "one(work); m += 1;")),
            ("mut_task_kept", ("mut Writes<_> work = Writes<_>(x.n);", "let work = Writes { at: &mut x.n };"), SETS,
             ("auto done = std::parallel_invoke(std::move(work)); m = m + 1;", "one(work); m += 1;"))):
        routes += ordered("workers", name, both, start, change, use, (), concurrent=True)
    routes += in_bodies("workers", "body_in_scope", tuple(a + b for a, b in zip(FORM_NUM, (
        WORKERS[0] + "class Bad {\npublic:\n  Bad() = default;\n  void operator()() { @BODY@ }\n};\n",
        WORKERS[1] + "struct Bad {}\nimpl Work for Bad { fn work(self) { @BODY@ } }\n"))),
        ("auto done = std::parallel_invoke(Bad()); m = m + 1;", "one(Bad {}); m += 1;"), (), concurrent=True)
    starts = ("auto t = std::thread::start([]() -> void { $ }); m = m + 1;", "let t = std::thread::spawn(|| { $ }); m += 1;")
    routes += form("workers", "body_started", both, *(tuple(text.replace("$", body) for text, body in zip(starts, bodies)) for bodies in FORM_BODY), (), concurrent=True)
    return tuple(routes)


# An object whose destructor reads its borrow, by where it lives: the declarations and the variable `o`.
ENDS_IN = {
    "itself": ("Ends<_> o = Ends<_>(x.n);", "let _o = Ends { at: &x.n };"),
    "generic": ("Holds<Ends<_>> o = Holds<Ends<_>>(Ends<_>(x.n));", "let _o = Keeps { item: Ends { at: &x.n } };"),
    "own_generic": ("Quits<V<_>> o = Quits<V<_>>(V<_>(x.n));", "let _o = Quits { item: V { value: &x.n } };"),
    "derived": ("More<_> o = More<_>(x.n);", "let _o = More { base: Ends { at: &x.n } };"),
    "field": ("Owns<_> o = Owns<_>(x.n);", "let _o = Owns { inner: Ends { at: &x.n } };"),
    "list": ("mut std::vector<Ends<_>> o{}; o.push_back(Ends<_>(x.n));", "let mut _o = Vec::new(); _o.push(Ends { at: &x.n });"),
    "closure": ("Ends<_> e = Ends<_>(x.n); auto o = [e = std::move(e)]() -> int { return 1; };",
                "let e = Ends { at: &x.n }; let _o = move || { let _e = &e; 1 };")}
ENDS = ("class Ends<lifetime a> {\npublic:\n  int&<a> at;\n  Ends(int&<a> at) : at(at) {}\n  ~Ends() { int now = this.at; }\n};\n"
        "class Holds<T> {\npublic:\n  mut T item;\n  Holds(mut T item) : item(std::move(item)) {}\n};\n"
        "class Quits<T> {\npublic:\n  mut T item;\n  Quits(mut T item) : item(std::move(item)) {}\n  ~Quits() { T& last = this.item; }\n};\n"
        "class More<lifetime a> : public Ends<a> {\npublic:\n  More(int&<a> at) : Ends<a>(at) {}\n};\n"
        "class Owns<lifetime a> {\npublic:\n  Ends<a> inner;\n  Owns(int&<a> at) : inner(Ends<_>(at)) {}\n};\n",
        "struct Ends<'a> { at: &'a i32 }\nimpl Drop for Ends<'_> { fn drop(&mut self) { let _now = *self.at; } }\n"
        "struct Keeps<T> { item: T }\nstruct Quits<T> { item: T }\nimpl<T> Drop for Quits<T> { fn drop(&mut self) { let _last = &self.item; } }\n"
        "struct More<'a> { base: Ends<'a> }\nstruct Owns<'a> { inner: Ends<'a> }\n")


def ended_objects() -> tuple[Route, ...]:
    routes, both = [], tuple(a + b for a, b in zip(FORM_NUM, ENDS))
    waits = " await std::async::yield_now();", " yield_now().await;"
    for where, made in ENDS_IN.items():
        for name, task, wait in (("function", False, ("", "")), ("task", True, ("", "")), ("task_over_await", True, waits)):
            right = tuple(f"{{ {start}{pause} }} {change}" for start, pause, change in zip(made, wait, SETS))
            wrong = tuple(f"{{ {start}{pause} {change} }}" for start, pause, change in zip(made, wait, SETS))
            routes += form("ended_object", f"{where}_in_{name}", both, tuple(f"{text} {end}" for text, end in zip(right, ("m = 1;", "m = 1;"))),
                           tuple(f"{text} {end}" for text, end in zip(wrong, ("m = 1;", "m = 1;"))), (), task=task)
    return tuple(routes)


# What a container or owner of the library lends: its start, the borrow, a change, and the use of `r`.
NUMBERS = "m = m + r;", "m += *r;"
LENT_BY = {
    "deque": (("mut std::deque<int> c{}; c.push_back(1);", "let mut c = VecDeque::new(); c.push_back(1);"), {
        "index": (("int& r = c[0u64];", "let r = &c[0];"), ("c.push_back(2);", "c.push_back(2);"), NUMBERS),
        "front": (("int& r = c.front();", "let r = c.front().unwrap();"), ("c.push_front(2);", "c.push_front(2);"), NUMBERS),
        "exclusive": (("mut int& r = c.front();", "let r = c.front_mut().unwrap();"), ("c.clear();", "c.clear();"), ("r = 1; m = m + 1;", "*r = 1; m += 1;")),
        "iterator": (("auto r = c.begin();", "let mut r = c.iter();"), ("c.clear();", "c.clear();"), ("m = m + *r;", "m += r.next().unwrap();"))}),
    "list": (("mut std::list<int> c{}; c.push_back(1);", "let mut c = LinkedList::new(); c.push_back(1);"), {
        "front": (("int& r = c.front();", "let r = c.front().unwrap();"), ("c.clear();", "c.clear();"), NUMBERS),
        "iterator": (("auto r = c.begin();", "let mut r = c.iter();"), ("c.pop_front();", "c.pop_front();"), ("m = m + *r;", "m += r.next().unwrap();"))}),
    "map": (("mut std::map<int, int> c{}; c.insert_or_assign(1, 1);", "let mut c = BTreeMap::new(); c.insert(1, 1);"), {
        "at": (("int& r = c.at(1);", "let r = &c[&1];"), ("c.clear();", "c.clear();"), NUMBERS),
        "find": (("auto r = c.find(1);", "let r = c.get(&1);"), ("c.insert_or_assign(2, 2);", "c.insert(2, 2);"), ("m = m + (*r).second;", "m += r.unwrap();")),
        "iterator": (("auto r = c.begin();", "let mut r = c.iter();"), ("c.clear();", "c.clear();"), ("m = m + (*r).second;", "m += r.next().unwrap().1;"))}),
    "hash_map": (("mut std::unordered_map<int, int> c{}; c.insert_or_assign(1, 1);", "let mut c = HashMap::new(); c.insert(1, 1);"), {
        "find": (("auto r = c.find(1);", "let r = c.get(&1);"), ("c.insert_or_assign(2, 2);", "c.insert(2, 2);"), ("m = m + (*r).second;", "m += r.unwrap();"))}),
    "set": (("mut std::set<int> c{}; c.insert(1);", "let mut c = BTreeSet::new(); c.insert(1);"), {
        "iterator": (("auto r = c.begin();", "let mut r = c.iter();"), ("c.clear();", "c.clear();"), ("m = m + *r;", "m += r.next().unwrap();"))}),
    "hash_set": (("mut std::unordered_set<int> c{}; c.insert(1);", "let mut c = HashSet::new(); c.insert(1);"), {
        "iterator": (("auto r = c.begin();", "let mut r = c.iter();"), ("c.clear();", "c.clear();"), ("m = m + *r;", "m += r.next().unwrap();"))}),
    "queue": (("mut std::queue<int> c{}; c.push(1);", "let mut c = VecDeque::new(); c.push_back(1);"), {
        "front": (("int& r = c.front();", "let r = c.front().unwrap();"), ("c.pop();", "c.pop_front();"), NUMBERS)}),
    "vector": (("mut std::vector<int> c{}; c.push_back(1); mut std::vector<int> d{};", "let mut c = Vec::new(); c.push(1); let mut d: Vec<i32> = Vec::new();"), {
        "back": (("mut int& r = c.back();", "let r = c.last_mut().unwrap();"), ("c.pop_back();", "c.pop();"), ("r = 1; m = m + 1;", "*r = 1; m += 1;")),
        "swapped": (("int& r = c[0u64];", "let r = &c[0];"), ("std::swap(c, d);", "std::mem::swap(&mut c, &mut d);"), NUMBERS),
        "found": (("auto r = std::find(c.begin(), c.end(), 1);", "let r = c.iter().find(|n| **n == 1);"), ("c.clear();", "c.clear();"), ("m = m + *r;", "m += r.unwrap();"))}),
    "shared": (("mut std::shared_ptr<int> c = std::make_shared<int>(1);", "let mut c = Rc::new(1);"), {
        "replaced": (("int& r = *c;", "let r = &*c;"), ("c = std::make_shared<int>(2);", "c = Rc::new(2);"), NUMBERS),
        "moved": (("int& r = *c;", "let r = &*c;"), ("auto d = std::move(c);", "let d = c;"), NUMBERS)}),
    "cell": (("std::ref_cell<int> c = std::ref_cell<int>(1); auto g = c.borrow();", "let c = RefCell::new(1); let g = c.borrow();"), {
        "guard_moved": (("int& r = *g;", "let r = &*g;"), ("auto d = std::move(g);", "let d = g;"), NUMBERS)}),
    "text": (('mut std::string c = std::string("a");', 'let mut c = String::from("a");'), {
        "part": (("std::string_view r = c.view().substr(0u64, 1u64);", "let r = &c.as_str()[0..1];"), ('c.append("bc");', 'c.push_str("bc");'),
                 ("m = m + int(r.size());", "m += r.len() as i32;"))})}
# `for` over the container, which its body changes.
LOOPED = {"vector": "c.push_back(2);", "deque": "c.push_back(2);", "list": "c.clear();", "set": "c.clear();", "hash_set": "c.clear();"}
LENDS = ("".join(f"import std.{name};\n" for name in ("deque", "list", "map", "set", "queue", "unordered_map", "unordered_set", "memory", "ref_cell", "algorithm")),
         "use std::{cell::RefCell, collections::{BTreeMap, BTreeSet, HashMap, HashSet, LinkedList, VecDeque}, rc::Rc};\n")


def library_elements() -> tuple[Route, ...]:
    routes, both = [], tuple(a + b for a, b in zip(LENDS, FORM_NUM))
    for owner, (made, lent) in LENT_BY.items():
        for name, (borrow, change, use) in lent.items():
            routes += ordered("library_element", f"{owner}_{name}", both, tuple(" ".join(parts) for parts in zip(made, borrow)), change, use, ())
        if change := LOOPED.get(owner):
            rust_change = change.replace("push_back", "push") if owner == "vector" else change
            loops = tuple((f"{made[0]} for (int& r : c) {{ m = m + r;{inside[0]} }}{after[0]}", f"{made[1]} for r in &c {{ m += *r;{inside[1]} }}{after[1]}")
                          for inside, after in ((("", ""), (f" {change}", f" {rust_change}")), ((f" {change}", f" {rust_change}"), ("", ""))))
            routes += form("library_element", f"{owner}_changed_in_loop", both, *loops, ())
    return tuple(routes)


ADDED = Group(
    "Forms that no pair contained. `std::formatter` and `std::formatting` are `Display`, `std::hash` and `std::hashing` are `Hash`. An initializer that runs code "
    "is a `LazyLock`, and a `thread_local` one a `thread_local!`. C's text argument is `&str` in a `for<'x> fn`. An async function that awaits itself is boxed. "
    "`std::parallel_invoke` is `std::thread::scope`, and `std::thread::start` is `std::thread::spawn`.",
    (Shape("formatted", formatted()), Shape("hashed", hashed()), Shape("initializer_calls", initialized()),
     Shape("native_argument", native_arguments()),
     Shape("async_condition", async_conditions()), Shape("async_static_generic", static_and_generic_tasks()),
     Shape("async_recursive", recursive_tasks()), Shape("workers", workers()),
     Shape("ended_object", ended_objects()), Shape("library_element", library_elements())))


# What travels along a route, by the direction in which its lifetime may change: a view may get a
# shorter one, a taker a longer one, and a cell none. `use` gives 1. `$K` is the class.
PAYLOADS = {
    "view": (("int&<a>", "return this.item;", "n"), ("&'a i32", "*self.item", "n")),
    "taker": (("std::function_ptr<int(int&<a>)>", "return this.item(x);", "std::function_ptr<int(int&)>(value)"),
              ("fn(&'a i32) -> i32", "(self.item)(x)", "value")),
    "cell": (("std::function_ptr<int&<a>(int&<a>)>", "return this.item(x);", "std::function_ptr<int&(int&)>(same)"),
             ("fn(&'a i32) -> &'a i32", "*(self.item)(x)", "same"))}
PAYLOAD = (
    "import std.functional;\nimport std.memory;\nimport std.optional;\nimport std.ref_cell;\nimport std.thread;\nimport std.utility;\n"
    "int one = 1;\nint value(int& x) { return x; }\nint& same(int& x) { return x; }\n"
    "[[unsafe_transfer, unsafe_share]] class $K<lifetime a> {\npublic:\n  $I item;\n  $K($I item) : item(item) {}\n"
    "  int use(int&<a> x) { $U }\n};\n"
    "$K<a> fresh<lifetime a>(int&<a> n) { return $K<a>($N); }\n$K<static> fixed() { return fresh(one); }\n"
    "int need($K<static> k) { return k.use(one); }\n",
    "use std::cell::RefCell;\nuse std::rc::Rc;\nstatic ONE: i32 = 1;\nfn value(x: &i32) -> i32 { *x }\nfn same(x: &i32) -> &i32 { x }\n"
    "#[derive(Clone, Copy)]\nstruct $K<'a> { item: $I }\nimpl<'a> $K<'a> { fn use_(&self, x: &'a i32) -> i32 { $U } }\n"
    "fn fresh<'a>(n: &'a i32) -> $K<'a> { $K { item: $N } }\nfn fixed() -> $K<'static> { fresh(&ONE) }\n"
    "fn need(k: $K<'static>) -> i32 { k.use_(&ONE) }\n")
# The way from `k`, a `$F`, to `back`, a `$T`, with what it declares.
PAYLOAD_ROUTES = {
    "assigned": (("", "$T back = k;"), ("", "let back: $T = k;")),
    "replaced": (("", "mut $T back = fixed_or(k); back = k;"), ("", "let mut back: $T = fixed_or(k); back = k;")),
    "called": (("$K<a> pass<lifetime a>($K<a> k) { return k; }\n", "$T back = pass(k);"),
               ("fn pass<'a>(k: $K<'a>) -> $K<'a> { k }\n", "let back: $T = pass(k);")),
    "generic": (("T pass<T>(T k) { return k; }\n", "$T back = pass(k);"), ("fn pass<T>(k: T) -> T { k }\n", "let back: $T = pass(k);")),
    "field": (("class Box<lifetime a> {\npublic:\n  $K<a> k;\n  Box($K<a> k) : k(k) {}\n};\n",
               "Box<$f> from = Box<$f>(k); Box<$t> into = from; $T back = into.k;"),
              ("struct Box1<'a> { k: $K<'a> }\n", "let from: Box1<$f> = Box1 { k }; let into: Box1<$t> = from; let back: $T = into.k;")),
    "generic_field": (("class Any<T> {\npublic:\n  T k;\n  Any(T k) : k(k) {}\n};\n",
                       "Any<$F> from = Any<$F>(k); Any<$T> into = from; $T back = into.k;"),
                      ("struct Any<T> { k: T }\n", "let from: Any<$F> = Any { k }; let into: Any<$T> = from; let back: $T = into.k;")),
    "kept": (("void keep<lifetime a>(mut std::vector<$K<a>>& all, $K<a> k) { all.push_back(k); }\n",
              "mut std::vector<$T> all{}; keep(all, k); $T back = all[0u64];"),
             ("fn keep<'a>(all: &mut Vec<$K<'a>>, k: $K<'a>) { all.push(k); }\n",
              "let mut all: Vec<$T> = Vec::new(); keep(&mut all, k); let back: $T = all[0];")),
    "list": (("", "mut std::vector<$F> from{}; from.push_back(k); std::vector<$T> into = std::move(from); $T back = into[0u64];"),
             ("", "let mut from: Vec<$F> = Vec::new(); from.push(k); let into: Vec<$T> = from; let back: $T = into[0];")),
    "unique": (("", "mut std::unique_ptr<$F> from = std::make_unique<$F>(k); std::unique_ptr<$T> into = std::move(from); $T back = *into;"),
               ("", "let from: Box<$F> = Box::new(k); let into: Box<$T> = from; let back: $T = *into;")),
    "shared": (("", "mut std::shared_ptr<$F> from = std::make_shared<$F>(k); std::shared_ptr<$T> into = std::move(from); $T back = *into;"),
               ("", "let from: Rc<$F> = Rc::new(k); let into: Rc<$T> = from; let back: $T = *into;")),
    "optional": (("", "mut std::optional<$F> from{k}; std::optional<$T> into = std::move(from); $T back = into.value();"),
                 ("", "let from: Option<$F> = Some(k); let into: Option<$T> = from; let back: $T = into.unwrap();")),
    "ref_cell": (("", "std::ref_cell<$F> from{k}; auto now = from.borrow(); $T back = *now;"),
                 ("", "let from: RefCell<$F> = RefCell::new(k); let now = from.borrow(); let back: $T = *now;")),
    "captured": (("", "auto give = [k]() -> $F { return k; }; $T back = give();"), ("", "let give = move || -> $F { k }; let back: $T = give();")),
    "virtual": (("class Source<lifetime a> {\npublic:\n  $K<a> k;\n  Source($K<a> k) : k(k) {}\n  virtual $K<a> get() { return this.k; }\n};\n"
                 "class More<lifetime a> : public Source<a> {\npublic:\n  More($K<a> k) : Source<a>(std::move(k)) {}\n  $K<a> get() override { return this.k; }\n};\n"
                 "$K<a> ask<lifetime a>(Source<a>& s) { return s.get(); }\n", "More<$f> more = More<$f>(k); $T back = ask(more);"),
                ("trait Source<'a> { fn get(&self) -> $K<'a>; }\nstruct More<'a> { k: $K<'a> }\n"
                 "impl<'a> Source<'a> for More<'a> { fn get(&self) -> $K<'a> { self.k } }\n"
                 "fn ask<'a>(s: &dyn Source<'a>) -> $K<'a> { s.get() }\n",
                 "let more: More<$f> = More { k }; let back: $T = ask(&more);")),
    "erased_callable": (("", "std::function<$T()> give{[k]() -> $F { return k; }}; $T back = give();"),
                        ("struct Give<'f, T> { f: Rc<dyn Fn() -> T + 'f> }\n", "let give: Give<$T> = Give { f: Rc::new(move || -> $F { k }) }; let back: $T = (give.f)();")),
    # Storage that keeps what a function gets with another lifetime, and hands it out with its own.
    "owned": (("class Own<lifetime a> {\n  mut std::uninitialized<$K<a>> raw{};\npublic:\n  Own() {}\n  void put<lifetime b>($K<b> k) mut requires $B {\n    unsafe {\n"
               "      std::initialize_owned_at(std::typed_address<$K<b>>(std::erase_address(this.raw.data())), this, k);\n    }\n  }\n"
               "  mut $K<a>&<this> get() mut { unsafe { return std::borrow_owned_mut_at(this.raw.data(), this); } }\n};\n",
               "mut Own<$t> own_k = Own<$t>(); own_k.put(k); $T back = own_k.get();"),
              ("struct Own<'a> { raw: Option<$K<'a>> }\nimpl<'a> Own<'a> {\n  fn put<'b>(&mut self, k: $K<'b>) where $B { self.raw = Some(k); }\n"
               "  fn get(&mut self) -> &mut $K<'a> { self.raw.as_mut().unwrap() }\n}\n",
               "let mut own_k: Own<$t> = Own { raw: None }; own_k.put(k); let back: $T = *own_k.get();")),
    # An argument whose lifetime is not the one that the type of the base or callable names.
    "virtual_argument": (("interface Target<T> { int invoke(T value); };\nclass Run<lifetime a> : public Target<$K<a>> {\npublic:\n  Run() {}\n"
                          "  int invoke($K<a> k) override { return k.use(one); }\n};\n"
                          "int ask<lifetime a, lifetime b>(Target<$K<a>>& target, $K<b> k) requires $B { return target.invoke(k); }\n",
                          "Run<$t> run{}; int got = ask(run, k);"),
                         ("trait Target<T> { fn invoke(&self, value: T) -> i32; }\nstruct Run;\nimpl<'a> Target<$K<'a>> for Run { fn invoke(&self, k: $K<'a>) -> i32 { k.use_(&ONE) } }\n"
                          "fn ask<'a, 'b>(target: &dyn Target<$K<'a>>, k: $K<'b>) -> i32 where $B { target.invoke(k) }\n",
                          "let run: &dyn Target<$T> = &Run; let got = ask(run, k);")),
    # The same without a class that implements the interface: the fault is only in the call.
    "interface_argument": (("interface Target<T> { int invoke(T value); };\n"
                            "int ask<lifetime a, lifetime b>(Target<$K<a>>& target, $K<b> k) requires $B { return target.invoke(k); }\n",
                            "int got = 1;"),
                           ("trait Target<T> { fn invoke(&self, value: T) -> i32; }\n"
                            "fn ask<'a, 'b>(target: &dyn Target<$K<'a>>, k: $K<'b>) -> i32 where $B { target.invoke(k) }\n",
                            "let got = 1;")),
    "callable_argument": (("int ask<lifetime a, lifetime b>(std::function<int($K<a>)>& target, $K<b> k) requires $B { return target(k); }\n",
                           "std::function<int($T)> run{[]($K<_> k) -> int { return 1; }}; int got = ask(run, k);"),
                          ("fn ask<'a, 'b>(target: &dyn Fn($K<'a>) -> i32, k: $K<'b>) -> i32 where $B { target(k) }\n",
                           "let run: &dyn Fn($T) -> i32 = &|k| 1; let got = ask(run, k);")),
    # Rust's `Any` is only for what is `static`, as the upcast and the downcast are.
    "downcast": (("interface Slot { int id(); };\nclass Held<T> : public Slot {\npublic:\n  T k;\n  Held(T k) : k(k) {}\n  int id() override { return 1; }\n};\n",
                  "auto from = std::upcast_shared<Slot, Held<$F>>(std::make_shared<Held<$F>>(k)); "
                  "auto into = from.downcast<Held<$T>>(); if (!into) { return 2; } $T back = into->k;"),
                 ("use std::any::Any;\nstruct Held<T> { k: T }\n",
                  "let from: Rc<dyn Any> = Rc::new(Held::<$F> { k }); let into = from.downcast::<Held<$T>>().ok().unwrap(); let back: $T = into.k;")),
}
# A thread gives or gets only what is `static`.
PAYLOAD_THREADS = {
    "thread_result": (("", "mut auto task = std::thread_result<$T>(); [[discard]] task.start([]() -> $K<static> { return fixed(); }); "
                           "auto done = task.join(); if (!done.has_value()) { return 2; } $T back = done.value();"),
                      ("", "let task = std::thread::spawn(|| -> $K<'static> { fixed() }); let done = task.join().unwrap(); let back: $T = done;")),
    "thread_function_result": (("", "mut auto task = std::thread_result<$T>(); [[discard]] task.start(fixed); "
                                    "auto done = task.join(); if (!done.has_value()) { return 2; } $T back = done.value();"),
                               ("", "let task = std::thread::spawn(fixed); let done = task.join().unwrap(); let back: $T = done;")),
    "thread_generic_result": (("[[unsafe_transfer]] class Any<T> {\npublic:\n  T k;\n  Any(T k) : k(k) {}\n};\n",
                               "mut auto task = std::thread_result<Any<$T>>(); [[discard]] task.start([]() -> Any<$K<static>> { return Any<$K<static>>(fixed()); }); "
                               "auto done = task.join(); if (!done.has_value()) { return 2; } $T back = done.value().k;"),
                              ("struct Any<T> { k: T }\n", "let task = std::thread::spawn(|| -> Any<$K<'static>> { Any { k: fixed() } }); "
                               "let done: Any<$T> = task.join().unwrap(); let back: $T = done.k;")),
}
# GTI has no way yet to put a view in these owners, to return it from a closure or a virtual
# method, or to get it from a thread.
PAYLOAD_WITHOUT_VIEW = ("virtual", "erased_callable", "downcast", "unique", "shared", "ref_cell", "captured", *PAYLOAD_THREADS)
# `own` lives longer than all of them, so that only the lifetimes in the types can be wrong.
# Where `k` comes from and how `back` is used, and for which payloads that is right.
PAYLOAD_ENDS = {
    "same": (("static", "static"), ("$F k = fixed();", "int n = need(back);"), ("let k: $F = fixed();", "let n = need(back);"), ("view", "taker", "cell")),
    "to_shorter": (("static", "_"), ("$F k = fixed();", "int n = back.use(own);"),
                   ("let k: $F = fixed();", "let n = back.use_(&own);"), ("view",)),
    "to_static": (("_", "static"), ("$F k = fresh(own);", "int n = need(back);"),
                  ("let k: $F = fresh(&own);", "let n = need(back);"), ("taker",)),
}

# What `put` and `ask` say about the lifetime `b` of what they get and the lifetime `a` of where it goes.
PAYLOAD_BOUNDS = {"same": ("outlives<b, a> && outlives<a, b>", "'b: 'a, 'a: 'b"), "to_shorter": ("outlives<b, a>", "'b: 'a"),
                  "to_static": ("outlives<a, b>", "'a: 'b")}

# Right, and refused so far, or refused without a verdict: the owner's rule (#1726), and a closure
# behind `std::function` that returns what it captured (#1729).
PAYLOAD_NOT_JUDGED = ("owned_taker_to_static", "erased_callable_cell_same", "erased_callable_taker_to_static", "erased_callable_cell_to_shorter")


def payloads(threads: bool) -> tuple[Route, ...]:
    """Each payload over each route, with a longer lifetime asked for, a shorter one and the same."""
    routes, shape = [], "payload_thread" if threads else "payload"
    for name, ways in (PAYLOAD_THREADS if threads else PAYLOAD_ROUTES).items():
        for payload, forms in PAYLOADS.items():
            for end, (lifetimes, *steps, right) in PAYLOAD_ENDS.items():
                if (threads and end == "to_static") or (payload == "view" and name in PAYLOAD_WITHOUT_VIEW):
                    continue
                texts = []
                for rust, (way, form_, (start, use)) in enumerate(zip(ways, forms, steps)):
                    if " back" not in way[1]:
                        use = ("int n = got;", "let n = got;")[rust]
                    kind = "Payload"
                    of = [f"'{x}" if rust else x for x in lifetimes]
                    fill = {"$F": f"{kind}<{of[0]}>", "$T": f"{kind}<{of[1]}>", "$f": of[0], "$t": of[1], "$K": kind,
                            "$I": form_[0], "$U": form_[1], "$N": form_[2], "$B": PAYLOAD_BOUNDS[end][rust]}
                    first = ("$K<a> fixed_or<lifetime a>($K<a> k) { return k; }\n", "fn fixed_or<'a>(k: $K<'a>) -> $K<'a> { k }\n")[rust]
                    declared = PAYLOAD[rust] + (first if "fixed_or" in way[1] else "") + way[0]
                    body = "\n  ".join((("int own = 1;", "let own = 1;")[rust], *(() if threads else (start,)), way[1], use))
                    texts.append(tuple(re.sub(r"\$[A-Za-z]", lambda m: fill[m[0]], text) for text in (declared, body)))
                (gti, gti_body), (rust_text, rust_body) = texts
                wrong = payload not in right
                routes.append(variant(f"{name}_{payload}_{end}", T(gti, rust_text), NONE, T(gti_body, rust_body), Pair("n", "n"), None,
                                      repeatable=False, inner=True, never=wrong, owners=("int",), holders=ONE, concurrent=threads,
                                      required=f"{name}_{payload}_{end}" not in PAYLOAD_NOT_JUDGED, unrelated=wrong and "$B" in ways[0][0],
                                      twin=f"{shape}.{name}_{payload}_same" if wrong else ""))
    return tuple(routes)


PAYLOAD_GROUP = Group(
    "A class that holds a reference (view), a function pointer that takes one (taker) or one that takes and gives one (cell) is the same "
    "struct in Rust, over the ways to store, return and pass a value. `std::thread_result` is the result of `std::thread::spawn`.",
    (Shape("payload", payloads(False)), Shape("payload_thread", payloads(True))))


GROUPS: dict[str, Group] = {
    "destructors": DESTRUCTORS, "closures": CLOSURES, "inheritance": INHERITANCE,
    "mut borrows": MUT_BORROWS, "own storage": OWN_STORAGE,
    "generics": GENERICS, "method results": RESULTS,
    "hidden borrows": HIDDEN_BORROWS, "missing bodies": ELSEWHERE,
    "library owners": LIBRARY, "globals": GLOBALS,
    "temporaries": TEMPORARIES, "mut places": MORE_MUT, "async": ASYNC,
    "control flow": FLOW, "other constructs": OTHERS,
    "ending holders": ENDINGS, "places": PLACES,
    "failures": FAILURES, "unwritten results": ELIDED, "variance": VARIANCE,
    "decided differences": DIFFERENCES, "operators": OPERATORS, "own storage given": GIVEN_STORAGE, "constants": CONSTANTS,
    "places and ends": PLACES_AND_ENDS, "lost needs": LOST_NEEDS,
    "statement ends": STATEMENT_ENDS, "task borrows": TASK_BORROWS,
    "own beside reference": OWN_BESIDE_REFERENCE,
    "constructor lifetime": CONSTRUCTOR_LIFETIMES,
    "static storage": STATIC_STORAGE, "global writers": GLOBAL_WRITERS,
    "written forms": FORMS,
    "form of the holder": HOLDER,
    "added forms": ADDED,
    "kept task": Group(
        "A task that is kept borrows what its call borrowed until `await`. A Rust future does the same, although it starts later and a "
        "dropped one ends. `std::async::cancel` only asks, so in Rust it returns the same future. In a comparison only the borrows count.",
        (Shape("kept_task", kept_tasks(), approximate="a Rust future starts later and may be dropped"),)),
    "closure pack": CLOSURE_PACKS,
    "payload": PAYLOAD_GROUP,
    "parameter bound": PARAMETER_BOUNDS}
# A program ends well if its last read gives 1. These routes read another number.
VALUES = {
    "from_receiver": 3, "consumed": 3, "late_reader": 8, "late_reader.nested": 12, "late_reader.result_kept": 4,
    "global_alias.field": 5, "global_alias.method": 5, "global_alias.reborrowed": 5,
    "payload_position.fourth_kept": 2, "payload_position.fourth_other_changed": 2,
    "two_steps.called": 3, "two_steps.called_middle": 3,
    "library_view.set_mut_iterator": 2, "library_view.unordered_set_mut_iterator": 2,
    **{f"disjoint_cursor.{kind}_{name}": value for kind in WALKED for name, value in (
        ("kept", 3), ("read_then_changed", 3), ("read_in_later_step", 2), ("all_kept", 2))}}


def with_value(shape: Shape) -> Shape:
    def changed(route: Route) -> Route:
        value = VALUES.get(f"{shape.name}.{route.name}", VALUES.get(shape.name))
        if value is None or route.never:
            return route
        read = Pair(*(f"{text} - {value - 1}" for text in (route.read.gti, route.read.rust)))
        return replace(route, read=read, direct=route.direct and replace(route.direct, read=read))
    return replace(shape, variants=tuple(map(changed, shape.variants)))


SHAPES: tuple[Shape, ...] = tuple(with_value(shape) for group in GROUPS.values() for shape in group.shapes)
VARIANTS: dict[str, Route] = {f"{shape.name}.{route.name}": route
                              for shape in SHAPES for route in shape.variants}


# The wrong program that stands beside a right one whose own wrong form has another name: the same objects and the same
# operation, with the one statement that makes it wrong. By shape: a pattern of the right name, and the wrong one.
PARTNERS: dict[str, tuple[tuple[str, str], ...]] = {
    "consumed": ((r"(\w+)_none_read_(moved|temporary)", r"\1_base_mut_\2"), (r"(\w+)_read_(moved|temporary)", r"\1_mut_\2")),
    "global_state": ((r"other_global", "written"),),
    "in_object": ((r"own_loop_read_first", "own_method_read_last"),),
    "from_receiver": ((r"receiver_changes", "field_changed"),),
    "generic_getter": ((r"(filled(?:_by_function|_by_object)?)_stored(?:_changed)?", r"\1_changed"), (r"stored(?:_changed)?", "branch_changed")),
    "disjoint_cursor": ((r"(\w+?)_read_then_changed", r"\1_changed"), (r"(\w+?)_all_kept", r"\1_same_element_changed"),
                        (r"(\w+?)_read_in_later_step", r"\1_same_element_changed")),
    "payload_position": ((r"(second|fourth)_other_changed", r"\1_kept_changed"),),
    "late_reader": ((r"(?!argument|earlier|moved).*", "earlier_reference"),),
    "late_receiver": ((r"field|field_of_this|local_passed|reference|this", "earlier_reference"),),
    "declared_operator": ((r"(\w+)_after_(seen|held)", r"\1_while_\2"), (r"(\w+)_(?:self|other)", r"\1_while_held")),
    "own_storage_lent": ((r"(\w+)_link_right", r"\1_field_wrong"),),
    "task_borrow": ((r"(\w+?)_owns_called_again_(?:right|together)", r"\1_changes_called_again_wrong"),
                    (r"(\w+_reads_outside)_called_again_(?:right|together)", r"\1_outside_changed_wrong")),
    "constructor_lifetime": ((r"(\w+)_uncalled_right", r"\1_called_wrong"),),
    "static_storage": ((r"(\w+)_read_(?:right|together)", r"\1_function_wrong"),
                       (r"(\w+)_native_(?:other|quiet)_(?:right|together)", r"\1_native_kept_wrong")),
    "kept_task": ((r"(\w+)_read_(?:right|together)", r"\1_changed_wrong"), (r"argument_question_(?:right|together)", "mut_argument_question_wrong"))}


def partner(route: str) -> str:
    """The route with the wrong program that belongs to this right one, or ""."""
    shape, _, name = route.partition(".")
    if VARIANTS[route].never if route in VARIANTS else True:
        return ""
    for pattern, wrong in PARTNERS.get(shape, ()):
        if (found := re.fullmatch(pattern, name)) and f"{shape}.{found.expand(wrong)}" in VARIANTS:
            return f"{shape}.{found.expand(wrong)}"
    return ""
