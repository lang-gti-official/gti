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

from dataclasses import dataclass
import re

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
    text = re.sub(r"\$H\((\w)\)",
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
            makes("owner", "auto call = [&o]() -> int { return $R($O); };",
                  "let call = || $R($O);", holders=ONE),
            makes("holder", HOLD[0] + "auto call = [&c]() -> int { return read(c); };",
                  HOLD[1] + "let call = || read(&c);"),
            makes("function_ref",
                  HOLD[0] + "auto fn = [&c]() -> int { return read(c); };\n"
                  "  std::function_ref<int()> call{fn};",
                  HOLD[1] + "let f = || read(&c);\n  let call: &dyn Fn() -> i32 = &f;",
                  imports=("std.functional",)),
            makes("changes", "mut auto change = [mut &o]() -> int { $S($W) return 1; };",
                  "let mut change = || { $S($W) 1 };",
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
                    T(KEEP[0] + "void run<G, A, B>(G fn, mut A& a, B b) { fn(a, b); }",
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
                     "d.base.put($M($O;_)); look(&d.base);"))),
              approximate="a base class is a field in Rust"),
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
                    FIRST, OUT, holders=COPYABLE))),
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

GROUPS: dict[str, Group] = {
    "destructors": DESTRUCTORS, "closures": CLOSURES, "inheritance": INHERITANCE,
    "mut borrows": MUT_BORROWS, "own storage": OWN_STORAGE,
    "generics": GENERICS, "method results": RESULTS}
SHAPES: tuple[Shape, ...] = tuple(shape for group in GROUPS.values() for shape in group.shapes)
VARIANTS: dict[str, Route] = {f"{shape.name}.{route.name}": route
                              for shape in SHAPES for route in shape.variants}
