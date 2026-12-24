"""Paired GTI and Rust programs for the borrow-verdict comparison.

A case is one choice from each axis:

  owner    what is borrowed, and how it changes
  holder   what keeps the borrow
  route    how the borrow gets into the holder
  control  whether the route runs once, under an `if`, or in a loop
  event    what happens to the owner before the holder's last use
  use      whether that last use reads the borrowed value or only the container

Every fragment is written once as a GTI/Rust pair, so the two programs of a case
say the same thing. A lifetime GTI elides or infers is written out in the Rust
text; otherwise the comparison would report GTI's lighter syntax as a
difference.

The `whole` use matters because a compiler that cannot read an element may still
have accepted the store that made it dangle.

Every program is valid apart from borrowing, and returns 0 when the last read
sees the value that was borrowed. An unsound program that is accepted can
therefore show itself by returning something else.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Callable, Iterator, NamedTuple


class Pair(NamedTuple):
    gti: str
    rust: str


@dataclass(frozen=True)
class Leaf:
    """The borrowed thing itself: `int&` or a text view."""

    name: str
    param: Pair   # with lifetime `a`
    elided: Pair  # GTI without a lifetime; Rust still written out
    other: Pair   # with an unrelated lifetime `b`
    value: Pair   # what a by-value parameter of the owned type looks like
    borrow_value: Pair
    local: Pair   # declares an owner `local` holding the value 1
    borrow_local: Pair
    read: Pair    # an int from a leaf named `{}`


INT = Leaf(
    "int",
    Pair("int&<a>", "&'a i32"),
    Pair("int&", "&'a i32"),
    Pair("int&<b>", "&'b i32"),
    Pair("int", "i32"),
    Pair("{}", "&{}"),
    Pair("int local = 1;", "let local = 1i32;"),
    Pair("local", "&local"),
    Pair("{}", "*{}"),
)
TEXT = Leaf(
    "text",
    Pair("std::string_view<a>", "&'a str"),
    Pair("std::string_view", "&'a str"),
    Pair("std::string_view<b>", "&'b str"),
    Pair("std::string", "String"),
    Pair("{}.view()", "&{}"),
    Pair('std::string local = std::string("abcdefghijklmnopqrstuvwxyz0123456789");',
         'let local = String::from("abcdefghijklmnopqrstuvwxyz0123456789");'),
    Pair("local.view()", "&local"),
    Pair("({}[0u64] == 'a' ? 1 : 7)", "(if {}.as_bytes()[0] == b'a' {{ 1 }} else {{ 7 }})"),
)


@dataclass(frozen=True)
class Owner:
    name: str
    leaf: Leaf
    declare: Pair      # declares `mut {}` holding the value 1
    borrow: Pair       # a leaf borrowed from `{}`
    write: Pair        # changes what the leaf refers to
    consume: Pair | None
    decls: Pair = Pair("", "")
    # The leaf alone does not keep the whole owner's other parts borrowed.
    sibling: Pair | None = None


OWNERS = {owner.name: owner for owner in (
    Owner("int", INT, Pair("mut int {} = 1;", "let mut {} = 1i32;"),
          Pair("{}", "&{}"), Pair("{} = 2;", "{} = 2;"), None),
    Owner("field", INT, Pair("mut Box {}{{}};", "let mut {} = Box2 {{ n: 1, m: 5 }};"),
          Pair("{}.n", "&{}.n"), Pair("{}.n = 2;", "{}.n = 2;"),
          Pair("take_box(std::move({}));", "take_box({});"),
          Pair("struct Box { mut int n = 1; mut int m = 5; Box() = default; };\n"
               "void take_box(Box value) {}",
               "struct Box2 { n: i32, m: i32 }\nfn take_box(_: Box2) {}"),
          Pair("{}.m = 6;", "{}.m = 6;")),
    Owner("element", INT,
          Pair("mut std::vector<int> {}{{}};\n  {}.push_back(1);",
               "let mut {}: Vec<i32> = Vec::new();\n  {}.push(1);"),
          Pair("{}[0u64]", "&{}[0]"),
          Pair("{}.reserve(4096u64);\n  {}[0u64] = 2;",
               "{}.reserve(4096);\n  {}[0] = 2;"),
          Pair("take_vector(std::move({}));", "take_vector({});"),
          Pair("void take_vector(std::vector<int> value) {}",
               "fn take_vector(_: Vec<i32>) {}")),
    Owner("string", TEXT,
          Pair('mut std::string {} = std::string("abcdefghijklmnopqrstuvwxyz0123456789");',
               'let mut {} = String::from("abcdefghijklmnopqrstuvwxyz0123456789");'),
          Pair("{}.view()", "{}.as_str()"),
          Pair('{} = std::string("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");',
               '{} = String::from("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");'),
          Pair("take_string(std::move({}));", "take_string({});"),
          Pair("void take_string(std::string value) {}",
               "fn take_string(_: String) {}")),
)}


@dataclass(frozen=True)
class Holder:
    """A type `C` that keeps one leaf."""

    name: str
    decls: Callable[[Leaf], Pair]
    type: Pair        # with lifetime `{}` (GTI `a`/`_`, Rust `'a`)
    make: Pair        # from a leaf `{}`; `@` is the GTI lifetime argument
    assignable: bool = True
    copyable: bool = True


def _view(leaf: Leaf) -> Pair:
    return Pair(
        f"struct View<lifetime a> {{\n  {leaf.param.gti} value;\n"
        f"  View({leaf.param.gti} value) : value(value) {{}}\n}};",
        f"#[derive(Clone, Copy)]\nstruct View<'a> {{ value: {leaf.param.rust} }}")


def _read(body: Pair, type_: Pair) -> Pair:
    return Pair(f"int read({type_.gti}& c) {{ {body.gti} }}",
                f"fn read(c: &{type_.rust}) -> i32 {{ {body.rust} }}")


def _join(*parts: Pair) -> Pair:
    return Pair("\n".join(p.gti for p in parts if p.gti),
                "\n".join(p.rust for p in parts if p.rust))


def _returning(leaf: Leaf, access: str) -> Pair:
    return Pair("return " + leaf.read.gti.format(access) + ";",
                leaf.read.rust.format(access))


def _view_decls(leaf: Leaf) -> Pair:
    return _join(_view(leaf), _read(_returning(leaf, "c.value"), Pair("View", "View")))


def _nested_decls(leaf: Leaf) -> Pair:
    return _join(
        _view(leaf),
        Pair("struct Outer<lifetime a> {\n  int tag;\n  View<a> inner;\n"
             "  Outer(View<a> inner) : tag(3), inner(inner) {}\n};",
             "#[derive(Clone, Copy)]\nstruct Outer<'a> { tag: i32, inner: View<'a> }"),
        _read(_returning(leaf, "c.inner.value"), Pair("Outer", "Outer")))


def _enum_decls(leaf: Leaf) -> Pair:
    read = Pair(
        "switch (c) {\n    case Slot::none: return 9;\n"
        "    case Slot::some(auto& value): return " + leaf.read.gti.format("value") + ";\n  }",
        "match c { Slot::None => 9, Slot::Some(value) => " + leaf.read.rust.format("value") + " }")
    if leaf is INT:
        read = Pair(read.gti, read.rust.replace("*value", "**value"))
    return _join(
        Pair(f"enum class Slot<lifetime a> {{ none, some({leaf.param.gti} value) }};",
             f"#[derive(Clone, Copy)]\nenum Slot<'a> {{ None, Some({leaf.param.rust}) }}"),
        _read(read, Pair("Slot", "Slot")))


def _enum_view_decls(leaf: Leaf) -> Pair:
    return _join(
        _view(leaf),
        Pair("enum class Wrap<lifetime a> { none, some(View<a> view) };",
             "#[derive(Clone, Copy)]\nenum Wrap<'a> { None, Some(View<'a>) }"),
        _read(Pair("switch (c) {\n    case Wrap::none: return 9;\n"
                   "    case Wrap::some(auto& view): return "
                   + leaf.read.gti.format("view.value") + ";\n  }",
                   "match c { Wrap::None => 9, Wrap::Some(view) => "
                   + leaf.read.rust.format("view.value") + " }"),
              Pair("Wrap", "Wrap")))


def _list_decls(leaf: Leaf) -> Pair:
    return _join(
        _view(leaf),
        Pair(f"std::vector<View<a>> list_of<lifetime a>({leaf.param.gti} x) {{\n"
             "  mut std::vector<View<a>> items{};\n  items.push_back(View<a>(x));\n"
             "  return items;\n}",
             f"fn list_of<'a>(x: {leaf.param.rust}) -> Vec<View<'a>> {{ vec![View {{ value: x }}] }}"),
        _read(Pair(_returning(leaf, "c[0u64].value").gti, _returning(leaf, "c[0].value").rust),
              Pair("std::vector<View>", "Vec<View>")))


HOLDERS = {holder.name: holder for holder in (
    Holder("class", _view_decls, Pair("View<{}>", "View<{}>"),
           Pair("View<@>({})", "View {{ value: {} }}")),
    Holder("nested", _nested_decls, Pair("Outer<{}>", "Outer<{}>"),
           Pair("Outer<@>(View<@>({}))", "Outer {{ tag: 3, inner: View {{ value: {} }} }}")),
    # A GTI enum that stores a reference has no assignment.
    Holder("enum", _enum_decls, Pair("Slot<{}>", "Slot<{}>"),
           Pair("Slot<@>::some({})", "Slot::Some({})"), assignable=False),
    Holder("enum_class", _enum_view_decls, Pair("Wrap<{}>", "Wrap<{}>"),
           Pair("Wrap<@>::some(View<@>({}))", "Wrap::Some(View {{ value: {} }})"),
           assignable=False),
    Holder("list", _list_decls, Pair("std::vector<View<{}>>", "Vec<View<{}>>"),
           Pair("list_of({})", "list_of({})"), copyable=False),
)}


@dataclass(frozen=True)
class Route:
    """How a borrow of `o` gets into something read at the end.

    `functions` may use the leaf and holder. `before` declares the destination,
    `store` puts the borrow there, and `read` is the expression for the last
    read. `whole` uses only the container. `owners` and `holders` limit a route
    that is written for particular ones. A route whose destination exists before the owner does can also be
    used with an owner that ends early.
    """

    name: str
    functions: Callable[["Context"], Pair]
    before: Callable[["Context"], Pair]
    store: Callable[["Context"], Pair]
    read: Pair
    assigns: bool = False
    repeatable: bool = True
    whole: Pair | None = None
    owners: tuple[str, ...] = ()
    holders: tuple[str, ...] = ()


class Context:
    def __init__(self, owner: Owner, holder: Holder):
        self.owner, self.holder, self.leaf = owner, holder, owner.leaf

    def type(self, region: str = "_") -> Pair:
        rust = {"_": "'_", "a": "'a", "b": "'b", "c": "'_"}[region]
        return Pair(self.holder.type.gti.format(region), self.holder.type.rust.format(rust))

    def elided_type(self) -> Pair:
        gti = self.holder.type.gti.replace("<{}>", "")
        return Pair(gti, self.holder.type.rust.format("'a"))

    def make(self, leaf: str | Pair, region: str = "_") -> Pair:
        leaf = leaf if isinstance(leaf, Pair) else Pair(leaf, leaf)
        return Pair(self.holder.make.gti.replace("@", region).format(leaf.gti),
                    self.holder.make.rust.format(leaf.rust))

    def borrow(self, name: str = "o") -> Pair:
        return Pair(self.owner.borrow.gti.format(name), self.owner.borrow.rust.format(name))


NOTHING = Pair("", "")
# Uses of a container that read no element.
OUT = Pair("(out.size() > 0u64 ? 1 : 2)", "if out.len() > 0 { 1 } else { 2 }")
SINK = Pair("(sink.items.size() > 0u64 ? 1 : 2)", "if sink.items.len() > 0 { 1 } else { 2 }")


def _none(_: Context) -> Pair:
    return NOTHING


def _boxes(c: Context) -> Pair:
    return Pair(f"mut std::vector<{c.type().gti}> out{{}};",
                "let mut out = Vec::new();")


def _pushes(body: Callable[[Context], Pair], signature: Callable[[Context], Pair]):
    def build(c: Context) -> Pair:
        s, b = signature(c), body(c)
        return Pair(f"void keep{s.gti} {{\n  {b.gti}\n}}", f"fn keep{s.rust} {{\n  {b.rust}\n}}")
    return build


def _push(c: Context, leaf: str | Pair, region: str = "_") -> Pair:
    made = c.make(leaf, region)
    return Pair(f"out.push_back({made.gti});", f"out.push({made.rust});")


def _keep_signature(leaf: str, gti_binders: str, rust_binders: str, region: str = "a"):
    def build(c: Context) -> Pair:
        held = c.type(region) if region else c.elided_type()
        x = getattr(c.leaf, leaf)
        return Pair(f"{gti_binders}(mut std::vector<{held.gti}>& out, {x.gti} x)",
                    f"{rust_binders}(out: &mut Vec<{held.rust}>, x: {x.rust})")
    return build


def _sink(add: Callable[[Context], Pair]) -> Callable[[Context], Pair]:
    def build(c: Context) -> Pair:
        held, member = c.type("a"), add(c)
        return Pair(
            f"class Sink<lifetime a> {{\npublic:\n  mut std::vector<{held.gti}> items{{}};\n"
            f"  {member.gti}\n}};",
            f"struct Sink<'a> {{ items: Vec<{held.rust}> }}\nimpl<'a> Sink<'a> {{\n"
            f"  {member.rust}\n}}")
    return build


def _returned(source: Callable[[Context], Pair]) -> Callable[[Context], Pair]:
    def build(c: Context) -> Pair:
        held, body = c.type("a"), source(c)
        return Pair(f"{held.gti} build<lifetime a>({c.leaf.param.gti} x) {{\n  {body.gti}\n}}",
                    f"fn build<'a>(x: {c.leaf.param.rust}) -> {held.rust} {{\n  {body.rust}\n}}")
    return build


def _return(c: Context, leaf: str | Pair) -> Pair:
    made = c.make(leaf, "a")
    return Pair(f"return {made.gti};", f"return {made.rust};")


def _local(c: Context) -> Pair:
    return Pair(c.leaf.local.gti + "\n  ", c.leaf.local.rust + "\n  ")


def _then(first: Pair, second: Pair) -> Pair:
    return Pair(first.gti + second.gti, first.rust + second.rust)


def _call(c: Context) -> Pair:
    b = c.borrow()
    return Pair(f"keep(out, {b.gti});", f"keep(&mut out, {b.rust});")


def _held(c: Context, value: Pair) -> Pair:
    return Pair(f"mut {c.type().gti} c = {value.gti};", f"let mut c = {value.rust};")


def _guarded(destructor: bool, kept: bool) -> Callable[[Context], Pair]:
    def build(c: Context) -> Pair:
        held = c.type("a")
        made = c.make(Pair("growing.values[0u64]", "&growing.values[0]"))
        drop = Pair("\n  ~Growing() { this.values.reserve(4096u64); this.values[0u64] = 2; }",
                    "\nimpl<'a> Drop for Growing<'a> {\n  fn drop(&mut self) "
                    "{ self.values.reserve(4096); self.values[0] = 2; }\n}")
        growing = Pair(
            "class Growing<lifetime a> {\npublic:\n  mut std::vector<int>&<a> values;\n"
            "  Growing(mut std::vector<int>&<a> values) : values(values) {}"
            + (drop.gti if destructor else "") + "\n};",
            "struct Growing<'a> { values: &'a mut Vec<i32> }" + (drop.rust if destructor else ""))
        use = Pair(
            f"void keep<lifetime a>(mut std::vector<{held.gti}>& out, Growing<a> growing) {{\n"
            f"  out.push_back({made.gti});\n}}",
            f"fn keep<'a>(out: &mut Vec<{held.rust}>, growing: Growing<'a>) {{\n"
            f"  out.push({made.rust});\n}}") if kept else Pair(
            f"{held.gti} build<lifetime a>(Growing<a> growing) {{\n  return {made.gti};\n}}",
            f"fn build<'a>(growing: Growing<'a>) -> {held.rust} {{\n  return {made.rust};\n}}")
        return _join(growing, use)
    return build


def _paired(swapped: bool, way: str) -> Callable[[Context], Pair]:
    def build(c: Context) -> Pair:
        a, b = c.leaf.param, c.leaf.other
        args = "y, x" if swapped else "x, y"
        first, second = args.split(", ")
        enum = c.holder.name == "enum"
        both = Pair(c.leaf.read.gti.format("left"), c.leaf.read.rust.format("left"))
        if enum:
            two = Pair(f"enum class Two<lifetime a, lifetime b> {{ none, both({a.gti} left, {b.gti} right) }};\n"
                       "int read_two(Two& c) {\n  switch (c) {\n    case Two::none: return 9;\n"
                       f"    case Two::both(auto& left, auto& right): return {both.gti};\n  }}\n}}",
                       f"enum Two<'a, 'b> {{ None, Both({a.rust}, {b.rust}) }}\n"
                       "fn read_two(c: &Two) -> i32 { match c { Two::None => 9, Two::Both(left, _) => "
                       f"{both.rust.replace('*left', '**left')} }} }}")
            made = Pair(f"Two<_, _>::both({args})", f"Two::Both({args})")
        else:
            two = Pair(f"struct Two<lifetime a, lifetime b> {{\n  {a.gti} left;\n  {b.gti} right;\n"
                       f"  Two({a.gti} left, {b.gti} right) : left(left), right(right) {{}}\n}};\n"
                       f"int read_two(Two& c) {{ return {c.leaf.read.gti.format('c.left')}; }}",
                       f"struct Two<'a, 'b> {{ left: {a.rust}, right: {b.rust} }}\n"
                       f"fn read_two(c: &Two) -> i32 {{ {c.leaf.read.rust.format('c.left')} }}")
            made = Pair(f"Two<_, _>({args})", f"Two {{ left: {first}, right: {second} }}")
        if way == "returned":
            use = Pair(f"Two<a, b> build<lifetime a, lifetime b>({a.gti} x, {b.gti} y) {{\n"
                       f"  return {made.gti};\n}}",
                       f"fn build<'a, 'b>(x: {a.rust}, y: {b.rust}) -> Two<'a, 'b> {{ {made.rust} }}")
        else:
            use = Pair("void keep<lifetime a, lifetime b>(mut std::vector<Two<a, b>>& out, "
                       f"{a.gti} x, {b.gti} y) {{\n  out.push_back({made.gti});\n}}",
                       f"fn keep<'a, 'b>(out: &mut Vec<Two<'a, 'b>>, x: {a.rust}, y: {b.rust}) "
                       f"{{ out.push({made.rust}); }}")
        return _join(two, use)
    return build


def _other(c: Context) -> Pair:
    """A holder of `p`, a second owner that outlives everything."""
    return _held(c, c.make(c.borrow("p")))


ROUTES = {route.name: route for route in (
    # Inside one function.
    Route("construct", _none, _none, lambda c: _held(c, c.make(c.borrow())),
          Pair("read(c)", "read(&c)"), repeatable=False),
    Route("copy", _none, _none,
          lambda c: _then(_held(c, c.make(c.borrow())),
                          Pair(f"\n  {c.type().gti} d = c;", "\n  let d = c.clone();")),
          Pair("read(d)", "read(&d)"), repeatable=False),
    Route("assign", _none, _other,
          lambda c: Pair(f"c = {c.make(c.borrow()).gti};", f"c = {c.make(c.borrow()).rust};"),
          Pair("read(c)", "read(&c)"), assigns=True),
    Route("push", _none, _boxes, lambda c: _push(c, c.borrow()),
          Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("push_moved", _none, _boxes,
          lambda c: Pair(f"mut {c.type().gti} t = {c.make(c.borrow()).gti};\n  "
                         "out.push_back(std::move(t));",
                         f"let t = {c.make(c.borrow()).rust};\n  out.push(t);"),
          Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    # Returned from a function.
    Route("returned", _returned(lambda c: _return(c, "x")), _none,
          lambda c: _held(c, Pair(f"build({c.borrow().gti})", f"build({c.borrow().rust})")),
          Pair("read(c)", "read(&c)"), repeatable=False),
    Route("returned_local", _returned(lambda c: _then(_local(c), _return(c, c.leaf.borrow_local))),
          _none, lambda c: _held(c, Pair(f"build({c.borrow().gti})", f"build({c.borrow().rust})")),
          Pair("read(c)", "read(&c)"), repeatable=False),
    # Kept by a function in its caller's container.
    Route("kept", _pushes(lambda c: _push(c, "x", "a"),
                          _keep_signature("param", "<lifetime a>", "<'a>")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("kept_unwritten", _pushes(lambda c: _push(c, "x"),
                                    _keep_signature("elided", "", "<'a>", "")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("kept_local", _pushes(lambda c: _then(_local(c), _push(c, c.leaf.borrow_local)),
                                _keep_signature("param", "<lifetime a>", "<'a>")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("kept_local_unwritten",
          _pushes(lambda c: _then(_local(c), _push(c, c.leaf.borrow_local)),
                  _keep_signature("elided", "", "<'a>", "")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("kept_unrelated", _pushes(lambda c: _push(c, "x"),
                                    _keep_signature("other", "<lifetime a, lifetime b>",
                                                    "<'a, 'b>")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("kept_list",
          lambda c: Pair(
              f"void keep(mut std::vector<std::vector<{c.elided_type().gti}>>& out, "
              f"{c.leaf.elided.gti} x) {{\n  mut std::vector<{c.type().gti}> part{{}};\n  "
              f"part.push_back({c.make('x').gti});\n  out.push_back(std::move(part));\n}}",
              f"fn keep<'a>(out: &mut Vec<Vec<{c.type('a').rust}>>, x: {c.leaf.param.rust}) {{\n"
              f"  let part = vec![{c.make('x').rust}];\n  out.push(part);\n}}"),
          lambda c: Pair(f"mut std::vector<std::vector<{c.type().gti}>> out{{}};",
                         "let mut out = Vec::new();"),
          _call, Pair("read(out[0u64][0u64])", "read(&out[0][0])"), whole=OUT),
    Route("kept_list_local",
          lambda c: Pair(
              f"void keep(mut std::vector<std::vector<{c.elided_type().gti}>>& out, "
              f"{c.leaf.elided.gti} x) {{\n  {c.leaf.local.gti}\n"
              f"  mut std::vector<{c.type().gti}> part{{}};\n  "
              f"part.push_back({c.make(c.leaf.borrow_local).gti});\n"
              "  out.push_back(std::move(part));\n}",
              f"fn keep<'a>(out: &mut Vec<Vec<{c.type('a').rust}>>, x: {c.leaf.param.rust}) {{\n"
              f"  {c.leaf.local.rust}\n"
              f"  let part = vec![{c.make(c.leaf.borrow_local).rust}];\n  out.push(part);\n}}"),
          lambda c: Pair(f"mut std::vector<std::vector<{c.type().gti}>> out{{}};",
                         "let mut out = Vec::new();"),
          _call, Pair("read(out[0u64][0u64])", "read(&out[0][0])"), whole=OUT),
    # Kept by an object.
    Route("method",
          _sink(lambda c: Pair(
              f"Sink() = default;\n  void add({c.leaf.param.gti} x) mut {{ "
              f"this.items.push_back({c.make('x', 'a').gti}); }}",
              "fn new() -> Self { Sink { items: Vec::new() } }\n  "
              f"fn add(&mut self, x: {c.leaf.param.rust}) {{ "
              f"self.items.push({c.make('x').rust}); }}")),
          lambda c: Pair("mut Sink<_> sink{};", "let mut sink = Sink::new();"),
          lambda c: Pair(f"sink.add({c.borrow().gti});", f"sink.add({c.borrow().rust});"),
          Pair("read(sink.items[0u64])", "read(&sink.items[0])"), whole=SINK),
    Route("method_local",
          _sink(lambda c: Pair(
              f"Sink() = default;\n  void add({c.leaf.param.gti} x) mut {{ {c.leaf.local.gti} "
              f"this.items.push_back({c.make(c.leaf.borrow_local).gti}); }}",
              "fn new() -> Self { Sink { items: Vec::new() } }\n  "
              f"fn add(&mut self, x: {c.leaf.param.rust}) {{ {c.leaf.local.rust} "
              f"self.items.push({c.make(c.leaf.borrow_local).rust}); }}")),
          lambda c: Pair("mut Sink<_> sink{};", "let mut sink = Sink::new();"),
          lambda c: Pair(f"sink.add({c.borrow().gti});", f"sink.add({c.borrow().rust});"),
          Pair("read(sink.items[0u64])", "read(&sink.items[0])"), whole=SINK),
    Route("constructor",
          _sink(lambda c: Pair(
              f"Sink({c.leaf.param.gti} x) {{ this.items.push_back({c.make('x', 'a').gti}); }}",
              f"fn new(x: {c.leaf.param.rust}) -> Self {{ "
              f"let mut s = Sink {{ items: Vec::new() }}; s.items.push({c.make('x').rust}); s }}")),
          _none,
          lambda c: Pair(f"Sink<_> sink{{{c.borrow().gti}}};",
                         f"let sink = Sink::new({c.borrow().rust});"),
          Pair("read(sink.items[0u64])", "read(&sink.items[0])"), repeatable=False,
          whole=SINK),
    # Written through a `mut` reference.
    Route("out_parameter",
          lambda c: Pair(
              f"void keep<lifetime a>(mut {c.type('a').gti}& out, {c.leaf.param.gti} x) {{\n"
              f"  out = {c.make('x', 'a').gti};\n}}",
              f"fn keep<'a>(out: &mut {c.type('a').rust}, x: {c.leaf.param.rust}) {{\n"
              f"  *out = {c.make('x').rust};\n}}"),
          _other,
          lambda c: Pair(f"keep(c, {c.borrow().gti});", f"keep(&mut c, {c.borrow().rust});"),
          Pair("read(c)", "read(&c)"), assigns=True),
    # Captured by a closure.
    Route("captured", _none, _none,
          lambda c: _then(_held(c, c.make(c.borrow())),
                          Pair("\n  auto call = [c]() -> int { return read(c); };",
                               "\n  let call = move || read(&c);")),
          Pair("call()", "call()"), repeatable=False),
    # Made through the `mut` reference of a by-value object whose destructor
    # writes through it. The unguarded forms have no destructor and are valid.
    *(Route(f"{name}_{way}", _guarded(destructor, way == "kept"),
            _boxes if way == "kept" else _none,
            (lambda c: Pair("keep(out, Growing<_>(o));", "keep(&mut out, Growing { values: &mut o });"))
            if way == "kept" else
            (lambda c: _held(c, Pair("build(Growing<_>(o))", "build(Growing { values: &mut o })"))),
            Pair("read(out[0u64])", "read(&out[0])") if way == "kept"
            else Pair("read(c)", "read(&c)"),
            repeatable=False, whole=OUT if way == "kept" else None, owners=("element",))
      for name, destructor in (("guarded", True), ("unguarded", False))
      for way in ("returned", "kept")),
    # Two lifetimes the wrong way round, and the same program the right way.
    *(Route(f"{name}_{way}", _paired(swapped, way),
            _none if way == "returned" else (lambda c: Pair("mut std::vector<Two<_, _>> out{};",
                                                            "let mut out = Vec::new();")),
            (lambda c: Pair(f"auto c = build({c.borrow().gti}, {c.borrow('p').gti});",
                            f"let c = build({c.borrow().rust}, {c.borrow('p').rust});"))
            if way == "returned" else
            (lambda c: Pair(f"keep(out, {c.borrow().gti}, {c.borrow('p').gti});",
                            f"keep(&mut out, {c.borrow().rust}, {c.borrow('p').rust});")),
            Pair("read_two(c)", "read_two(&c)") if way == "returned"
            else Pair("read_two(out[0u64])", "read_two(&out[0])"),
            repeatable=False, whole=OUT if way == "kept" else None, holders=("class", "enum"))
      for name, swapped in (("swapped", True), ("ordered", False))
      for way in ("returned", "kept")),
    # A reference to a by-value parameter that itself holds a borrow.
    Route("kept_parameter",
          lambda c: Pair(
              f"struct Ref<lifetime a, lifetime b> {{\n  {c.type('b').gti}&<a> item;\n"
              f"  Ref({c.type('b').gti}&<a> item) : item(item) {{}}\n}};\n"
              f"void keep(mut std::vector<Ref>& out, {c.elided_type().gti} x) {{\n"
              "  out.push_back(Ref<_, _>(x));\n}",
              f"struct Ref<'a, 'b> {{ item: &'a {c.type('b').rust} }}\n"
              f"fn keep<'a, 'b>(out: &mut Vec<Ref<'a, 'b>>, x: {c.type('b').rust}) {{\n"
              "  out.push(Ref { item: &x });\n}"),
          lambda c: Pair("mut std::vector<Ref<_, _>> out{};", "let mut out = Vec::new();"),
          lambda c: Pair(f"keep(out, {c.make(c.borrow()).gti});",
                         f"keep(&mut out, {c.make(c.borrow()).rust});"),
          Pair("read(out[0u64].item)", "read(out[0].item)"), whole=OUT),
)}


# Each event is (name, text placed after the store). `ends` declares the owner in
# an inner scope that closes before the last read.
EVENTS = ("none", "write", "write_after_use", "write_sibling", "move", "ends")
CONTROLS = ("once", "if", "loop")
USES = ("value", "whole")


@dataclass(frozen=True)
class Case:
    owner: str
    holder: str
    route: str
    control: str
    event: str
    use: str

    @property
    def key(self) -> str:
        return "/".join((self.owner, self.holder, self.route, self.control, self.event, self.use))


def _indent(text: str, by: str = "  ") -> str:
    return "\n".join(by + line.strip() if line.strip() else line for line in text.split("\n"))


def _fill(pair: Pair, name: str) -> Pair:
    return Pair(pair.gti.replace("{{", "\x01").replace("}}", "\x02").replace("{}", name)
                .replace("\x01", "{").replace("\x02", "}"),
                pair.rust.replace("{{", "\x01").replace("}}", "\x02").replace("{}", name)
                .replace("\x01", "{").replace("\x02", "}"))


def admissible(case: Case) -> bool:
    owner, holder, route = OWNERS[case.owner], HOLDERS[case.holder], ROUTES[case.route]
    if route.owners and case.owner not in route.owners:
        return False
    if route.holders and case.holder not in route.holders:
        return False
    if route.assigns and not holder.assignable:
        return False
    if case.route in ("copy", "captured") and not holder.copyable:
        return False
    if case.use == "whole" and route.whole is None:
        return False
    if case.control != "once" and not route.repeatable:
        return False
    if case.event == "move" and owner.consume is None:
        return False
    if case.event == "write_sibling" and owner.sibling is None:
        return False
    # The destination must exist before an owner that ends early.
    if case.event == "ends" and not route.repeatable:
        return False
    return True


def render(case: Case) -> Pair:
    owner, holder, route = OWNERS[case.owner], HOLDERS[case.holder], ROUTES[case.route]
    c = Context(owner, holder)
    declare = _fill(owner.declare, "o")
    second = _fill(owner.declare, "p")
    before, store, functions = route.before(c), route.store(c), route.functions(c)
    if case.control == "if":
        store = Pair("if (yes()) {\n    " + store.gti + "\n  }",
                     "if yes() {\n    " + store.rust + "\n  }")
    elif case.control == "loop":
        store = Pair("for (mut int i = 0; i < 2; ++i) {\n    " + store.gti + "\n  }",
                     "for _ in 0..2 {\n    " + store.rust + "\n  }")
    last = route.read if case.use == "value" else route.whole
    read = Pair(f"int seen = {last.gti};", f"let seen = {last.rust};")
    write = _fill(owner.write, "o")
    parts: list[Pair] = [second]
    if case.event == "ends":
        parts += [before, Pair("{", "{"), declare, store, Pair("}", "}"), read]
    else:
        parts += [declare, before, store]
        if case.event == "none":
            parts += [read]
        elif case.event == "write":
            parts += [write, read]
        elif case.event == "write_after_use":
            parts += [read, write]
        elif case.event == "write_sibling":
            parts += [_fill(owner.sibling, "o"), read]
        elif case.event == "move":
            parts += [_fill(owner.consume, "o"), read]
    body = Pair("\n".join(_indent(p.gti) for p in parts if p.gti),
                "\n".join(_indent(p.rust) for p in parts if p.rust))
    decls = _join(owner.decls, holder.decls(owner.leaf), functions)
    gti = ("import std.string;\nimport std.string_view;\nimport std.utility;\n"
           "import std.vector;\n\nbool yes() { return true; }\n"
           f"{decls.gti}\n\nint main() {{\n{body.gti}\n  return seen - 1;\n}}\n")
    rust = ("#![allow(warnings)]\nfn yes() -> bool { true }\n"
            f"{decls.rust}\n\nfn main() {{\n{body.rust}\n"
            "  std::process::exit(seen - 1);\n}\n")
    return Pair(gti, rust)


def cases() -> Iterator[Case]:
    for owner in OWNERS:
        for holder in HOLDERS:
            for route in ROUTES:
                for control in CONTROLS:
                    for event in EVENTS:
                        for use in USES:
                            case = Case(owner, holder, route, control, event, use)
                            if admissible(case):
                                yield case


def parse_key(key: str) -> Case:
    case = Case(*key.split("/"))
    if (case.owner not in OWNERS or case.holder not in HOLDERS or case.route not in ROUTES
            or case.control not in CONTROLS or case.event not in EVENTS
            or case.use not in USES or not admissible(case)):
        raise ValueError(f"no such case: {key}")
    return case
