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

from dataclasses import dataclass, replace
from functools import cache
from itertools import combinations
import re
from typing import Callable, Iterable, Iterator, NamedTuple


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
    shared: Pair  # the leaf of a `mut` reference named `{}`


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
    Pair("{}", "&*{}"),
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
    Pair("{}.view()", "{}.as_str()"),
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
    peek: Pair = Pair("", "")        # reads the borrowed part
    mut_borrow: Pair = Pair("", "")  # a `mut` reference to the borrowed part of `o`
    # What the owner itself borrows for as long as it lives; `@` in `declare`.
    held: Owner | None = None
    # Declarations that follow the holder's; `@METHODS@` stands for the route's `methods`.
    late: Pair = Pair("", "")

    def mut_type(self, region: str) -> Pair:
        gti, rust = ("std::string", "String") if self.leaf is TEXT else ("int", "i32")
        return Pair(f"mut {gti}&" + ("" if region == "e" else f"<{region}>"),
                    f"&'{'a' if region == 'e' else region} mut {rust}")

    @property
    def mut_read(self) -> Pair:
        """An int from a `mut` reference named `{}`."""
        if self.leaf is TEXT:
            return Pair("({}.view()[0u64] == 'a' ? 1 : 7)",
                        "(if {}.as_bytes()[0] == b'a' {{ 1 }} else {{ 7 }})")
        return Pair("{}", "*{}")

    @property
    def mut_write(self) -> Pair:
        """A write through a `mut` reference that leaves the same value."""
        if self.leaf is TEXT:
            value = '"abcdefghijklmnopqrstuvwxyz0123456789"'
            return Pair(f"{{}} = std::string({value});", f"*{{}} = String::from({value});")
        return Pair("{} = 1;", "*{} = 1;")


OWNERS = {owner.name: owner for owner in (
    Owner("int", INT, Pair("mut int {} = 1;", "let mut {} = 1i32;"),
          Pair("{}", "&{}"), Pair("{} = 2;", "{} = 2;"), None,
          peek=Pair("int peek = {};", "let peek = {};"), mut_borrow=Pair("o", "&mut o")),
    Owner("field", INT, Pair("mut Box {}{{}};", "let mut {} = Box2 {{ n: 1, m: 5 }};"),
          Pair("{}.n", "&{}.n"), Pair("{}.n = 2;", "{}.n = 2;"),
          Pair("take_box(std::move({}));", "take_box({});"),
          Pair("struct Box { mut int n = 1; mut int m = 5; Box() = default; };\n"
               "void take_box(Box value) {}",
               "struct Box2 { n: i32, m: i32 }\nfn take_box(_: Box2) {}"),
          Pair("{}.m = 6;", "{}.m = 6;"),
          Pair("int peek = {}.n;", "let peek = {}.n;"), Pair("o.n", "&mut o.n")),
    Owner("element", INT,
          Pair("mut std::vector<int> {}{{}};\n  {}.push_back(1);",
               "let mut {}: Vec<i32> = Vec::new();\n  {}.push(1);"),
          Pair("{}[0u64]", "&{}[0]"),
          Pair("{}.reserve(4096u64);\n  {}[0u64] = 2;",
               "{}.reserve(4096);\n  {}[0] = 2;"),
          Pair("take_vector(std::move({}));", "take_vector({});"),
          Pair("void take_vector(std::vector<int> value) {}",
               "fn take_vector(_: Vec<i32>) {}"),
          peek=Pair("int peek = {}[0u64];", "let peek = {}[0];"),
          mut_borrow=Pair("o[0u64]", "&mut o[0]")),
    Owner("string", TEXT,
          Pair('mut std::string {} = std::string("abcdefghijklmnopqrstuvwxyz0123456789");',
               'let mut {} = String::from("abcdefghijklmnopqrstuvwxyz0123456789");'),
          Pair("{}.view()", "{}.as_str()"),
          Pair('{} = std::string("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");',
               '{} = String::from("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");'),
          Pair("take_string(std::move({}));", "take_string({});"),
          Pair("void take_string(std::string value) {}",
               "fn take_string(_: String) {}"),
          peek=Pair("int peek = int({}.size());", "let peek = {}.len();"),
          mut_borrow=Pair("o", "&mut o")),
)}


def _object(name: str, held: Owner, type_: Pair, view: Pair, peek: Pair) -> Owner:
    """An object with own parts, `n` and `inner.n`, that also holds a borrow of `held`."""
    leaf = held.leaf
    value, written = (Pair(*(re.sub(r"^.*? = |;$", "", text) for text in pair))
                      for pair in (held.declare, held.write))
    result = Pair("int&", "&i32") if leaf is INT else Pair("std::string_view", "&str")
    return Owner(
        name, leaf, Pair("mut Own<_> {}{{@}};", "let mut {} = Own::new(@);"),
        Pair(*(f"{{}}.{part}" for part in view)) if leaf is TEXT else Pair("{}.n", "&{}.n"),
        Pair(f"{{}}.n = {written.gti};", f"{{}}.n = {written.rust};"),
        Pair("take_own(std::move({}));", "take_own({});"),
        late=Pair(f"struct Inner {{ mut {type_.gti} n = {value.gti}; Inner() = default; }};\n"
             f"class Own<lifetime a> {{\npublic:\n  mut Inner inner{{}};\n"
             f"  mut {type_.gti} n = {value.gti};\n  mut int m = 5;\n  {leaf.param.gti} link;\n"
             f"  Own({leaf.param.gti} link) : link(link) {{}}\n"
             f"  {result.gti} part() {{ return this.{view.gti}; }}\n@METHODS@}};\n"
             "void take_own<lifetime a>(Own<a> value) {}",
             f"struct Inner {{ n: {type_.rust} }}\n"
             f"struct Own<'a> {{ inner: Inner, n: {type_.rust}, m: i32, link: {leaf.param.rust} }}\n"
             f"impl<'a> Own<'a> {{\n  fn new(link: {leaf.param.rust}) -> Self {{\n"
             f"    Own {{ inner: Inner {{ n: {value.rust} }}, n: {value.rust}, m: 5, link }}\n  }}\n"
             f"  fn part(&self) -> {result.rust} {{ &self.n }}\n@METHODS@}}\nfn take_own(_: Own) {{}}"),
        sibling=Pair("{}.m = 6;", "{}.m = 6;"), peek=peek, held=held)


# Only for routes that name them in `owners`.
OBJECTS = {owner.name: owner for owner in (
    _object("object", OWNERS["int"], Pair("int", "i32"), Pair("n", "n"),
            Pair("int peek = {}.n;", "let peek = {}.n;")),
    _object("text_object", OWNERS["string"], Pair("std::string", "String"),
            Pair("n.view()", "n.as_str()"),
            Pair("int peek = int({}.n.size());", "let peek = {}.n.len();")),
)}
ALL_OWNERS = OWNERS | OBJECTS


# The same programs with raw pointers in place of references. No checker looks at those,
# so they show what the memory check sees of a program that is really wrong.
RAW = replace(INT, param=Pair("const int*", ""), elided=Pair("const int*", ""),
              other=Pair("const int*", ""), borrow_local=Pair("&local", ""),
              read=Pair("raw_read({})", ""), shared=Pair("raw_shared({})", ""))
RAW_DECLS = Pair("int raw_read(const int* p) { unsafe { return *p; } }\n"
                 "const int* raw_shared(int* p) { return p; }\n"
                 "const int* raw_leaf(const int* p) { return p; }\n"
                 "void raw_write(int* p) { unsafe { *p = 1; } }", "")


class RawOwner(Owner):
    def mut_type(self, region: str) -> Pair:
        return Pair("int*", "")

    mut_read = Pair("raw_read({})", "")
    mut_write = Pair("raw_write({});", "")


def raw_owner(owner: Owner) -> Owner:
    return RawOwner(**{**owner.__dict__, "leaf": RAW, "borrow": Pair(f"raw_leaf(&{owner.borrow.gti})", ""),
                       "mut_borrow": Pair("&" + owner.mut_borrow.gti, ""),
                       "decls": _join(owner.decls, RAW_DECLS)})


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
    # Placed between the event and the last read.
    finish: Callable[["Context"], Pair] = lambda _: Pair("", "")
    imports: tuple[str, ...] = ()
    # No choice on the other axes makes the program valid.
    never: bool = False
    # The signature leaves out a relation that the body needs, on purpose. Rust then
    # rejects the function whatever its caller does.
    unrelated: bool = False
    # The fault is inside: what ends is not `o`. An event that also ends or changes `o`
    # would give the program a second reason to be rejected and hide the first.
    inner: bool = False
    # The stored borrow is a `mut` one, so a loop that stores it twice is wrong without any
    # event, and an event that is wrong too would be a second fault.
    exclusive: bool = False
    # The type of what keeps the borrow has no place for its lifetime, so only a `static`
    # borrow is right. An event would be a second fault, except that the owner ends early.
    static: bool = False
    # The same with the bodies that the judged program leaves out. Only this one can run.
    linked: "Route | None" = None
    # What the store does with a borrow of `p`, the second owner: "keeps" it beside the one
    # of `o`, or "replaces" it. Each owner has events of its own, one owner at a time. Only a
    # store that makes the borrow of `p` itself, "keeps", works with a `p` that ends early.
    second: str = ""
    # The route that has the other kind, accepted or rejected, when one function or statement
    # cannot be both. Together they need both kinds.
    twin: str = ""
    # The same without inheritance or a virtual call. GTI has to judge both alike, which
    # needs no Rust.
    flat: "Route | None" = None
    # A difference between the languages that is decided, and its name. `direct` is what Rust
    # says about the same words. The route's own Rust text is what the rule means.
    difference: str = ""
    direct: "Route | None" = None
    # `main` is an async function, so the store and the last read may await.
    awaits: bool = False
    # The program needs threads, which GTI has only in its concurrent execution profile.
    concurrent: bool = False
    # The new checker has to judge every program of the route as rustc does.
    required: bool = False
    # The route whose text the raw twin uses. Written lifetimes would still be checked there.
    raw: str = ""
    # Methods of the object `Own`, each on a line.
    methods: Callable[["Context"], Pair] = lambda _: Pair("", "")
    # The part of an object that the store borrows.
    part: str = ""
    # Owner and holder pairs that GTI cannot write in this shape.
    excludes: Callable[[Owner, str], bool] = lambda owner, holder: False


class Context:
    def __init__(self, owner: Owner, holder: Holder):
        self.owner, self.holder, self.leaf = owner, holder, owner.leaf

    def type(self, region: str = "_") -> Pair:
        rust = {"_": "'_", "c": "'_"}.get(region, f"'{region}")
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
        left, right = "left" if enum else "c.left", "right" if enum else "c.right"
        # 1 when both still have their first value.
        both = Pair(*(f"{read.format(left)} + {read.format(right)} - 1" for read in c.leaf.read))
        if enum:
            two = Pair(f"enum class Two<lifetime a, lifetime b> {{ none, both({a.gti} left, {b.gti} right) }};\n"
                       "int read_two(Two& c) {\n  switch (c) {\n    case Two::none: return 9;\n"
                       f"    case Two::both(auto& left, auto& right): return {both.gti};\n  }}\n}}",
                       f"enum Two<'a, 'b> {{ None, Both({a.rust}, {b.rust}) }}\n"
                       "fn read_two(c: &Two) -> i32 { match c { Two::None => 9, Two::Both(left, right) => "
                       f"{both.rust.replace('*', '**')} }} }}")
            made = Pair(f"Two<_, _>::both({args})", f"Two::Both({args})")
        else:
            two = Pair(f"struct Two<lifetime a, lifetime b> {{\n  {a.gti} left;\n  {b.gti} right;\n"
                       f"  Two({a.gti} left, {b.gti} right) : left(left), right(right) {{}}\n}};\n"
                       f"int read_two(Two& c) {{ return {both.gti}; }}",
                       f"struct Two<'a, 'b> {{ left: {a.rust}, right: {b.rust} }}\n"
                       f"fn read_two(c: &Two) -> i32 {{ {both.rust} }}")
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


def _inner(name: str, *arguments, **options) -> Route:
    return Route(name, *arguments, inner=True, **options)


def _other(c: Context) -> Pair:
    """A holder of `p`, a second owner."""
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
          Pair("read(c)", "read(&c)"), assigns=True, second="replaces"),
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
    _inner("returned_local", _returned(lambda c: _then(_local(c), _return(c, c.leaf.borrow_local))),
          _none, lambda c: _held(c, Pair(f"build({c.borrow().gti})", f"build({c.borrow().rust})")),
          Pair("read(c)", "read(&c)"), repeatable=False),
    # Kept by a function in its caller's container.
    Route("kept", _pushes(lambda c: _push(c, "x", "a"),
                          _keep_signature("param", "<lifetime a>", "<'a>")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("kept_unwritten", _pushes(lambda c: _push(c, "x"),
                                    _keep_signature("elided", "", "<'a>", "")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    _inner("kept_local", _pushes(lambda c: _then(_local(c), _push(c, c.leaf.borrow_local)),
                                _keep_signature("param", "<lifetime a>", "<'a>")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    _inner("kept_local_unwritten",
          _pushes(lambda c: _then(_local(c), _push(c, c.leaf.borrow_local)),
                  _keep_signature("elided", "", "<'a>", "")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT),
    Route("kept_unrelated", _pushes(lambda c: _push(c, "x"),
                                    _keep_signature("other", "<lifetime a, lifetime b>",
                                                    "<'a, 'b>")),
          _boxes, _call, Pair("read(out[0u64])", "read(&out[0])"), whole=OUT, unrelated=True),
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
    _inner("kept_list_local",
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
    _inner("method_local",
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
          Pair("read(c)", "read(&c)"), assigns=True, second="replaces"),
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
            repeatable=False, whole=OUT if way == "kept" else None, owners=("element",),
            inner=destructor)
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
            repeatable=False, whole=OUT if way == "kept" else None, holders=("class", "enum"),
            unrelated=swapped, second="keeps")
      for name, swapped in (("swapped", True), ("ordered", False))
      for way in ("returned", "kept")),
    # A reference to a by-value parameter that itself holds a borrow.
    _inner("kept_parameter",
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
# `write_second` and `ends_second` do the same to `p`, and leave `o` alone.
EVENTS = ("none", "write", "write_after_use", "write_sibling", "move", "ends",
          "write_second", "ends_second")
# `read` reads the owner, which only a `mut` borrow forbids. `write_held` writes what the
# object `o` borrows. (That cannot end before `o`, which holds it.) `borrow_again` and
# `mut_again` borrow a second time what a `mut` borrow has.
SHAPE_EVENTS = (*EVENTS, "read", "write_held", "borrow_again", "mut_again")
CONTROLS = ("once", "if", "loop")
# `called` is `value` through a function that gets the vector. It exists where selecting the
# element directly is an internal error today, which would hide the verdict.
USES = ("value", "whole")
CALLED = "called"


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


def read_by_call(case: Case) -> Pair | None:
    """What the function that reads for `case` gets, if a direct read is an internal error."""
    read = find_route(case.route).read
    if read == Pair("read(out[0u64][0u64])", "read(&out[0][0])"):  # GTI issue 1394
        return Pair("first(out[0u64])", "first(&out[0])")
    if (read == Pair("read(out[0u64])", "read(&out[0])") and case.owner in ("string", "text_object")
            and case.holder in ("enum", "enum_class")):  # GTI issue 1307
        return Pair("first(out)", "first(&out)")
    return None


def with_calls(chosen: Iterable[Case]) -> Iterator[Case]:
    """The cases, and each one that reads a value again with the read in a function."""
    for case in chosen:
        yield case
        if case.use == "value" and read_by_call(case):
            yield replace(case, use=CALLED)


# Each of these programs has its own function, and what follows its call in `main` changes nothing.
ADDED_FORMS = ("formatted.", "hashed.", "initializer_calls.", "native_argument.", "async_condition.", "async_static_generic.", "async_recursive.", "workers.",
               "ended_object.", "library_element.")


def admissible(case: Case) -> bool:
    if case.use == CALLED:
        return read_by_call(case) is not None and admissible(replace(case, use="value"))
    owner, holder, route = ALL_OWNERS[case.owner], HOLDERS[case.holder], find_route(case.route)
    if route.excludes(owner, case.holder):
        return False
    if case.owner not in (route.owners or OWNERS):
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
    if case.event in ("ends", "ends_second") and not route.repeatable and not (
            route.second == "keeps" and route.whole):
        return False
    if case.event in ("borrow_again", "mut_again") and not (route.exclusive and not route.part):
        return False
    if case.event == "write_held" and owner.held is None:
        return False
    if case.event == "write_second" and not route.second:
        return False
    if case.event == "ends_second" and route.second != "keeps":
        return False
    if route.static and case.event not in ("none", "ends"):
        return False
    # A function that is wrong in itself needs no wrong caller beside it.
    alone = route.inner or route.unrelated
    if route.exclusive and case.control == "loop" and case.event != "none":
        return False
    if case.event == "write_after_use" and case.route.startswith(("statement_end.", "block_end.", "task_borrow.", "own_beside.", "constructor_lifetime.", "static_storage.", "kept_task.",
                                                                    *ADDED_FORMS)):
        return False  # many programs, and the event in `main` changes nothing for them
    return not alone or case.event in ("none", "write_after_use")


def render_raw(case: Case) -> str | None:
    """The GTI program with raw pointers in place of the borrows, if it has one.

    Text becomes an element of a list, which is also on the heap. `list` has a function
    whose result needs a borrow, and a payload enum with a raw pointer is an internal
    error today, so a class takes their place.
    """
    owner = {"string": "element", "text_object": "object"}.get(case.owner, case.owner)
    case = replace(case, owner=owner, use="value" if case.use == CALLED else case.use,
                   holder="class" if case.holder in ("list", "enum") else case.holder)
    case = replace(case, route=find_route(case.route).raw or case.route)
    if find_route(case.route).holders and case.holder not in find_route(case.route).holders:
        return None
    owner, route = raw_owner(ALL_OWNERS[case.owner]), find_route(case.route)
    # A pointer field needs a first value.
    return re.sub(r"^( *)((?:const )?int\* \w+);", r"\1mut \2 = nullptr;",
                  render(case, owner, route.linked or route).gti, flags=re.M)


def render(case: Case, owner: Owner | None = None, route: Route | None = None) -> Pair:
    owner = owner or ALL_OWNERS[case.owner]
    holder, route = HOLDERS[case.holder], route or find_route(case.route)
    c = Context(owner, holder)
    held, declare, second = [], _fill(owner.declare, "o"), _fill(owner.declare, "p")
    if owner.held:  # `o` borrows `x`, and `p` borrows `y`
        held = [_fill(owner.held.declare, name) for name in "xy"]
        declare, second = (Pair(*(text.replace("@", part.format(name)) for text, part
                                  in zip(made, owner.held.borrow)))
                           for made, name in ((declare, "x"), (second, "y")))
    before, store, functions = route.before(c), route.store(c), route.functions(c)
    if case.control == "if":
        store = Pair("if (yes()) {\n    " + store.gti + "\n  }",
                     "if yes() {\n    " + store.rust + "\n  }")
    elif case.control == "loop":
        store = Pair("for (mut int i = 0; i < 2; ++i) {\n    " + store.gti + "\n  }",
                     "for _ in 0..2 {\n    " + store.rust + "\n  }")
    last = route.whole if case.use == "whole" else route.read
    if callable(last):
        last = last(c)
    if case.use == CALLED:
        last, of = read_by_call(case), c.elided_type()
        functions = _join(functions, Pair(
            f"int first(std::vector<{of.gti}>& list) {{ return read(list[0u64]); }}",
            f"fn first(list: &Vec<{c.type().rust}>) -> i32 {{ read(&list[0]) }}"))
    read = Pair(f"int seen = {last.gti};", f"let seen = {last.rust};")
    changed = f"o.{route.part}" if route.part else "o"
    write = _fill(owner.write, changed)
    finish = route.finish(c)
    parts: list[Pair] = [*held, second]
    if case.event == "ends_second":
        parts = [*held, declare, before, Pair("{", "{"), second, store, Pair("}", "}"), finish, read]
    elif case.event == "ends":
        parts += [before, Pair("{", "{"), declare, store, Pair("}", "}"), finish, read]
    else:
        parts += [declare, before, store]
        if case.event == "none":
            parts += [finish, read]
        elif case.event == "write":
            parts += [write, finish, read]
        elif case.event == "write_held":
            parts += [_fill(owner.held.write, "x"), finish, read]
        elif case.event == "write_second":
            parts += [_fill(owner.write, "p"), finish, read]
        elif case.event == "write_after_use":
            parts += [finish, read, write]
        elif case.event == "write_sibling":
            parts += [_fill(owner.sibling, "o"), finish, read]
        elif case.event == "move":
            parts += [_fill(owner.consume, "o"), finish, read]
        elif case.event == "borrow_again":
            again = c.borrow()
            parts += [Pair(f"{c.leaf.elided.gti} again = {again.gti};", f"let again = {again.rust};"),
                      finish, read]
        elif case.event == "mut_again":
            parts += [Pair(f"{owner.mut_type('e').gti} again = {owner.mut_borrow.gti};",
                           f"let again = {owner.mut_borrow.rust};"), finish, read]
        elif case.event == "read":
            parts += [_fill(owner.peek, changed), finish, read]
    body = Pair("\n".join(_indent(p.gti) for p in parts if p.gti),
                "\n".join(_indent(p.rust) for p in parts if p.rust))
    methods = route.methods(c)
    late = Pair(*(text.replace("@METHODS@", method) for text, method in zip(owner.late, methods)))
    decls = _join(owner.decls, holder.decls(owner.leaf), late, functions)
    main = Pair("int main()", "fn main()")
    if route.awaits:  # nothing runs the Rust program, which is only checked
        main = Pair("async int main()", "async fn main_task()")
    # The owners hold 1. A last borrow of `p` after the write to `p` has to show the write.
    status = Pair("seen - 1", "seen - 1")
    if case.event == "write_second" and case.use != "whole" and re.search(r"\bp\b", finish.gti):
        status = Pair("(seen == 1 ? 1 : 0)", "(seen == 1) as i32")
    gti = (CONCURRENT * route.concurrent + "import std.string;\nimport std.string_view;\nimport std.utility;\n"
           "import std.vector;\n" + "".join(f"import {name};\n" for name in route.imports)
           + "\nbool yes() { return true; }\n"
           f"{decls.gti}\n\n{main.gti} {{\n{body.gti}\n  return {status.gti};\n}}\n")
    rust = ("#![allow(warnings)]\nfn yes() -> bool { true }\n"
            f"{decls.rust}\n\n{main.rust} {{\n{body.rust}\n"
            f"  std::process::exit({status.rust});\n}}\n" + ("fn main() {}\n" if route.awaits else ""))
    return Pair(gti, rust)


# The first line of a program with threads, as in the tests of GTI.
CONCURRENT = "//@ execution-profile: concurrent\n"


def profile(source: str) -> list[str]:
    """The arguments that `gti` needs for the program."""
    return ["--execution-profile", "concurrent"] if CONCURRENT in source else []


# The shapes whose bodies are closures, stored callables, methods or overrides.
BESIDE_UNSAFE = frozenset((
    "capture_copy", "capture_reference", "store_into_capture", "initialized_capture",
    "stored_function", "called_through_value", "erased_swap", "interface_owner", "erased_reference",
    "virtual_store", "override_keeps", "override_returns", "method_result", "held_or_own",
    "own_name", "late_receiver", "in_object", "base_field", "construct"))
UNRELATED = "unsafe { free(nullptr); }"


def _body_header_suffix(header: str) -> bool:
    """Recognize the generated function suffix without regex backtracking.

    Each candidate stops at the next parenthesis unless a requires-clause
    completes the match, so all failed scans together are linear in the header.
    """
    size = len(header)

    def space(at: int) -> int:
        while at < size and header[at].isspace():
            at += 1
        return at

    def requires(at: int) -> bool:
        return (header.startswith("requires", at) and at + 8 < size
                and header[at + 8].isspace())

    for close, char in enumerate(header):
        if char != ")":
            continue
        at = close + 1
        while True:
            at = space(at)
            modifier = next((word for word in ("mut", "override", "const", "&&", "&")
                             if header.startswith(word, at)), None)
            if modifier is None:
                break
            at += len(modifier)
        if at == size or requires(at):
            return True
        if not header.startswith("->", at):
            continue
        at = space(at + 2)
        start = at
        while at < size and header[at] not in "()":
            if at > start and header[at - 1].isspace() and requires(at):
                return True
            at += 1
        if at == size and at > start:
            return True
    return False


def beside_unsafe(source: str) -> str:
    """The program with an `unsafe` block that touches nothing at the start of every body.

    Such a block must never change what a checker says about the code outside it.
    """
    parts, start = [], 0
    for at, sign in enumerate(source):
        if sign != "{":
            continue
        header = re.split(r"[;{}]", source[start:at])[-1].strip()
        header = re.sub(r"^(?:\w+:\s+)?(?://[^\n]*\s+)*", "", header)
        body = (header.count("(") == header.count(")")
                and _body_header_suffix(header)
                and not re.match(r"(?:else\s+)?(?:if|for|while|switch|case|constexpr)\b", header))
        parts.append(source[start:at + 1] + (f" {UNRELATED}" if body else ""))
        start = at + 1
    text = "".join(parts) + source[start:]
    if "void free(" in text:
        return text
    imports = re.match(r"(?:(?://[^\n]*|import [^\n]*|)\n)*", text).end()
    return f'{text[:imports]}extern "C" {{ void free(void* p); }}\n{text[imports:]}'


def cases() -> Iterator[Case]:
    yield from with_calls(_product())
    yield from shape_cases()


def _product() -> Iterator[Case]:
    for owner in OWNERS:
        for holder in HOLDERS:
            for route in ROUTES:
                for control in CONTROLS:
                    for event in EVENTS:
                        for use in USES:
                            case = Case(owner, holder, route, control, event, use)
                            if admissible(case):
                                yield case


def sample(selected: list[Case]) -> set[Case]:
    """The cases that also run under the memory check.

    That is every shape case, and of the full product the cases that cover each pair of
    choices once.
    """
    crossed = [case for case in selected if case.route in ROUTES]
    return set(cover(crossed, 2)) | {case for case in selected if case.route not in ROUTES}


FIRST_SET = "first set"


def shape_of(case: Case) -> str:
    return FIRST_SET if case.route in ROUTES else case.route.split(".")[0]


def group_of(shape: str) -> str:
    return next((name for name, group in _shapes().GROUPS.items()
                 if any(shape == member.name for member in group.shapes)), FIRST_SET)


def shapes() -> dict[str, str]:
    """Every shape, and how its Rust programs differ in structure, if they do."""
    return {FIRST_SET: ""} | {shape.name: shape.approximate for shape in _shapes().SHAPES}


def _shapes():
    from debug import rust_borrow_shapes  # it uses the classes above
    return rust_borrow_shapes


def find_route(name: str) -> Route:
    """A route of this module, or `shape.variant` of a group."""
    return ROUTES[name] if name in ROUTES else _shapes().VARIANTS[name]


@cache
def shape_cases() -> tuple[Case, ...]:
    """Few cases of each shape that still contain every pair of choices.

    The pairs are covered by programs that some choice could make valid. A variant
    that is never valid would hide what the others do, so each choice appears with it
    once.
    """
    chosen: list[Case] = []
    for shape in _shapes().SHAPES:
        live = [f"{shape.name}.{v.name}" for v in shape.variants if not v.never]
        chosen += cover(_choices(live), 2)
        for variant in shape.variants:
            if variant.never:
                chosen += cover(_choices([f"{shape.name}.{variant.name}"]), 1)
        chosen += (Case(*key.split("/")) for key in shape.also)
    return tuple(with_calls(chosen))


def _choices(routes: list[str]) -> list[Case]:
    return [case for route in routes for owner in ALL_OWNERS for holder in HOLDERS
            for control in CONTROLS for event in SHAPE_EVENTS for use in USES
            if admissible(case := Case(owner, holder, route, control, event, use))]


def cover(possible: list[Case], size: int) -> list[Case]:
    """Greedily picks cases until every admissible choice of `size` axes occurs."""
    wanted = {case: set(combinations(enumerate(case.key.split("/")), size)) for case in possible}
    missing = set().union(*wanted.values()) if wanted else set()
    chosen = []
    while missing:
        # `max` keeps the first of equals, so the selection never changes by itself.
        best = max(possible, key=lambda case: len(wanted[case] & missing))
        chosen.append(best)
        missing -= wanted[best]
    return chosen


def parse_key(key: str) -> Case:
    case = Case(*key.split("/"))
    try:
        known = (case.owner in ALL_OWNERS and case.holder in HOLDERS and case.control in CONTROLS
                 and case.event in (EVENTS if case.route in ROUTES else SHAPE_EVENTS)
                 and case.use in (*USES, CALLED) and admissible(case))
    except KeyError:
        known = False
    if not known:
        raise ValueError(f"no such case: {key}")
    return case
