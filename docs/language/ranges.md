# Ranges and iterators

## Mutable contiguous views

`std.span` provides `std::mutable_span<T>`, an exclusive, move-only view of
initialized elements. `vector<T>::as_mutable_span() mut` and
`string::as_mutable_span() mut` create checked views of their current size, not
their spare capacity. This slice uses the source-defined prefix-owner
representation; construction from fixed arrays, arbitrary pointers and native
memory is not supplied.

The familiar operations are `size`, `empty`, checked `at`/`operator[]`,
`front`, `back`, `first(count)`, `last(count)` and `subspan(offset, count)`.
Empty end subspans are valid; element access, front/back on empty views, and
invalid subranges raise defined bounds failure. Subviews retain the original
storage and their parent loan; they do not allocate or copy elements.

A mutable receiver returns mutable element references and exclusive subviews.
Read-only access returns read-only elements. `as_span()` creates a checked
shared view without transferring ownership. While a shared child or any copy
of it remains live, the exclusive parent cannot be used for mutation or moved.
When children end, parent access resumes. Owner mutation/reallocation,
movement and destruction cannot invalidate a live view.

`begin_mut()` supports mutable range-for; `begin()`/`end()` support read-only
iteration. A retained iterator protects both the physical carrier and its
stored owner dependencies. No public type name grants borrowing permission;
ordinary user-defined carriers follow the same rules.

See [composable I/O](io.md#composable-buffered-io) for `std::byte_buffer` and
byte-slice transports.

## Range protocol

### Structured bindings

Range loops can decompose a fixed-array element or the public direct fields of
an element record, in declaration order:

```gti
for (auto [key, value] : entries) { use(key, value); }
for (auto& [key, value] : entries) { use(key, value); }
for (mut auto& [key, value] : entries) { update(key, value); }
```

The first form owns the current element under the normal value-binding rules:
copying from a borrowed range requires a copyable element, while a consuming
range transfers the element. The second form borrows the current element.
The first two forms create read-only projections. The explicit `mut auto&`
form selects normal mutable iteration and creates mutable references to each
component. It requires mutable access to every component (record fields must themselves
permit mutation, such as fields declared `mut`); it cannot upgrade a
stored read-only reference. Disjoint fields can be mutated independently while
the exclusive iteration loan prevents conflicting access to the range.
Decomposition adds no copies or allocations. Their checked references cannot outlive the current iteration
or invalidate its range. Moving an individual component is not supported.

The number of names must match the number of components. Private fields,
inherited storage and nested patterns are not supported. Mutable value patterns
(`mut auto [a, b]`) are not supported; use `mut auto&` for mutable projections.
This syntax applies to ordinary range-for loops, not classic for initializers
or compile-time expansion loops. Local structured declarations retain their
existing owning-only rules.

### Consuming values

An owned range can yield independent values through an exact read-only
`bool has_next()` and exact mutable `T take_next() mut`, both with no
parameters. This protocol applies when the class has neither `begin` nor
`begin_mut`; existing iterator/sentinel ranges keep their existing protocol.
The range and yielded values cannot contain checked borrowed state. Legacy
non-owning text handles (`string_view` and `c_string`) cannot be yielded by this
protocol because their type traits do not prove expression-independent ownership. A value
binding is required; reference bindings are rejected. `T` may be move-only
and need not support default construction or assignment.

```gti
auto values = split(line);
for (auto value : std::move(values).into_range()) {
  row.insert(headers[index].clone(), std::move(value));
  index++;
}
```

`vector<T>::into_range() &&` transfers the vector's allocation and live
elements to a range. `values` is unavailable after the explicit move. The
range expression is evaluated once and moved into a hidden mutable cursor;
each successful `take_next()` initializes a fresh iteration-local value.
`continue` checks `has_next()` again. `break`, return and defined failure
clean up the current value and the cursor normally. An element transferred
elsewhere remains owned by its destination.

The vector range owns a shrinking live interval, not a vector with vacant
slots. It yields elements in index order without cloning, replacement objects
or additional allocation, and destroys the remaining interval in reverse
order on exit. A first destructor failure still drains the remaining objects;
a second failure follows the ordinary failure-during-cleanup rule.

The protocol is structural: unrelated user-defined classes may implement it
in ordinary GTI. Neither `std::vector` nor the `into_range` name grants any
compiler permission. Generic code can express the two method requirements
with ordinary member constraints. This new owning storage path is implemented
by the LLVM backend; it does not extend the deprecated C++ backend.

### Borrowed traversal

The iterator/sentinel and complete-range contracts below describe GTI's own
checked traversal model, not native C++ iterator requirements.

GTI range iteration is structural. The compiler does not recognize
`std::range`, `std::array`, `std::vector`, or any other public library name.
The implemented range-loan layer supports two compiler-verified strategies:
direct indexed traversal of a fixed array and the exact member protocol below
for a nominal class. Both strategies support read-only iteration and bounded
mutable element iteration.
Iterators and sentinels may be self-contained values or source-defined checked
carriers. A cursor can retain shared or exclusive references and nested owner
dependencies through the ordinary stored-reference rules. The physical cursor
and range shells remain distinct from the external storage they protect.
Range lowering adds its dedicated traversal/element loans; a library name
grants no permission.

```gti
for (T value : range) {
  use(value);
}
```

The compiler evaluates the range expression exactly once. For a read-only
loop, an addressable lvalue is retained by one read-only hidden owner
reference. When the range expression is a call returning a mutable
reference, the read-only loop retains that call's mutable loan for the whole
traversal, but every element it binds is read-only. For a mutable-reference
loop, an addressable lvalue must provide a
mutable place and is retained by one exclusive hidden owner reference. An
owned prvalue is transferred into hidden loop storage and can supply either
access mode. A second range carrier borrows that owner. Nominal read-only
ranges then use the equivalent compiler-private core sequence. Ordinary local
`auto&` inference is also implemented; these generated names and bindings are
still only an explanatory model:

```gti
auto owner = range;            // read-only reference for an lvalue, owned value for a prvalue
auto& stable_range = owner;
mut auto iterator = stable_range.begin();
auto sentinel = stable_range.end();
for (; iterator != sentinel; ++iterator) {
  T value = *iterator;
  use(value);
}
```

A mutable-reference declaration selects a distinct mutable endpoint instead
of overloading the read-only operation:

```gti
mut auto owner = range;        // mutable reference for an lvalue, owned value for a prvalue
mut auto& stable_range = owner;
mut auto iterator = stable_range.begin_mut();
auto sentinel = stable_range.end();
for (; iterator != sentinel; ++iterator) {
  mut T& value = *iterator;
  mutate(value);
}
```

`begin_mut()` is ordinary source-level protocol, not special C++ lookup. Its
iterator must retain the exclusive range dependency and return a mutable
checked reference from mutable dereference. Keeping the mutable endpoint
separate lets ordinary read-only calls such as `range.begin()` and
`range.end()` remain usable without accidentally requesting an exclusive
loan.

The names above are explanatory. Real lowering uses reserved generated
bindings that are absent from completion, semantic tokens, and user lookup.
Diagnostics produced by those operations map to the source `:` rather than a
synthetic identifier span.
For a fixed `T[N]`, the same plan uses an exact `uint64_t` index from zero to
`N` and checked array element selection. It does not synthesize pointers,
require public `begin`/`end` members, decay the array, or ask the C++ backend to
perform native range lookup. `continue` targets the core increment block and
`break` targets the range cleanup block.

The hidden steps follow the ordinary full-expression order in
[Execution Section 4.2.3](execution.md#423-full-expressions-and-cleanup). The
range expression executes once, followed by `begin()` and `end()` in that
order for a read-only nominal range, or `begin_mut()` and `end()` for a mutable
one. Each comparison completes before the body; the
element binding and its read-only or mutable child loan are live only for that
iteration and end before increment; increment completes before the next
comparison. The sentinel, iterator, range carrier, and owner are cleaned in
reverse initialization order on normal completion, `break`, `return`, and
every defined failure path. An owned temporary is destroyed exactly once after
its last active child loan; emitted C++ lifetime extension is not language
authority.

## Read-only structural protocol

A range must provide accessible, exact zero-argument `begin()` and `end()`
members. `begin()` returns an iterator value. `end()` may return the same type
or a distinct sentinel type.

The iterator must provide:

- `operator!=(Sentinel&)` or `operator!=(Sentinel)`, with one exact read-only
  reference parameter or copyable by-value parameter accepting the sentinel;
- read-only `operator*()`, returning a checked reference, an independent
  copyable value without borrowed state, or a copyable value whose borrowed
  state lies only in the iterator's own lifetime parameters (a
  [cursor-region yield](#cursor-region-yields));
- `void operator++() mut`, the prefix increment operation.

These are ordinary GTI methods. Access control, generic substitution, receiver
mutability, exact overload matching, virtual dispatch, result ownership, and
borrow checks all run through the normal frontend. C++ argument-dependent
lookup and native range-for semantics are never consulted.

The comparison must be unambiguous for a named sentinel. Public library end
sentinels containing only a position or an empty end marker are passed by
value, so explicit loops may compare `iterator != owner.end()` directly.
Reference-taking application sentinels remain supported, but still require a
stable named argument; this is not an exception to temporary-reference
binding. The structural requirement promises the named-argument operation,
not that every conforming sentinel accepts temporary arguments.

A by-value loop declaration such as `for (T value : range)` copies a referenced
element, or owns the independent value produced by dereference. It therefore
rejects copying a move-only lvalue. `for (T& value : range)` and
`for (auto& value : range)` bind a loop-bounded, non-escaping, read-only non-null
reference. When dereference returns an independent value, the compiler owns
that result in hidden per-iteration storage and borrows it for the body.
Existing reference yields remain aliases and do not copy the element.
Every derived borrow, including a body-local cleanup guard's borrow, must end
before advancement or any loop exit. Ordinary cleanup destroys the independent
value after its borrowers. Assigning through the read-only reference or
storing, capturing, or returning it beyond the iteration is ill-formed.
This also applies when the range belongs to the receiver and a method called
on the element returns a reference into that element.
This range-local materialization does not permit ordinary reference binding to
temporaries elsewhere, or mutable element access to a value-yielding range.

### Cursor-region yields

A read-only `operator*` may return a copyable value that carries borrowed
state when every region its signature writes is one of the iterator class's
own lifetime parameters (or `static`). Such a value borrows what the cursor
stores, never the cursor itself:

```gti
class chunk_cursor<lifetime owner> {
  std::span<int, owner> source;
  mut uint64_t first;
public:
  std::span<int, owner> operator*() { return this.source.subspan(this.first, uint64_t(2)); }
  void operator++() mut { this.first = this.first + uint64_t(2); }
  bool operator!=(chunk_end end) { return this.first + uint64_t(2) <= this.source.size(); }
};

auto kept = *cursor;
++cursor;              // valid: `kept` borrows the vector, not the cursor
use(kept, *cursor);
```

The rule is structural: the yielded type may be any copyable borrow carrier,
such as an application `window<lifetime w>` holding `Data&<w>`; no library
type is named. The signature is the contract, exactly as for a named method
returning the same type (see
[lifetime parameters](ownership-and-lifetimes.md#lifetime-parameters-and-elision)),
and the body is checked against it: returning a view of storage the cursor
owns under a stored region reports `GTI-S2127`.

The declaration is rejected with `GTI-S2022` when the yield would borrow the
receiver: a region written `this`, an elided region (`std::span<int>` or
`window` with no region argument, also inside a type argument such as
`holder<window>`), a mutable or consuming receiver, or a non-copyable carrier.
Legacy text handles (`string_view`, `c_string`) remain rejected as yields; their
owner is tracked per value by the
[stored-view rules](ownership-and-lifetimes.md#owner-tracked-view-fields), not
by a signature region.

A range loop accepts the yield by value, with an explicit carrier type, or by
reference (`auto&`), where the hidden per-iteration owner holds the yield. In
every form the element retains its own loan on the cursor's referent: the
range owner cannot be mutated, moved or destroyed while it is live, and it
cannot escape that owner. Advancing the cursor does not end it. Semantics
records the fact on the range plan; HIR preserves it and the MIR verifier
proves that the element's loan is a read-only stored loan on a place the
cursor's own stored loan protects, never the cursor, the range shell or an
escaping loan, and that the selected `operator*` returns the value supplied by
the cursor's stored fields.

A by-reference lambda capture is ranged over exactly like a reference
parameter: the traversal takes its own reborrow of the captured referent,
beneath the capture's loan, whether the traversal is read-only or mutable.
Using the captured container while that traversal is live is therefore the
same borrow conflict as using a reference parameter's referent.

Read-only loans are shared: nested or otherwise simultaneous read-only
traversals may retain the same local, field, or owned range. Each traversal
still owns a distinct range plan and loop-bounded element loan. A mutable
traversal remains exclusive and therefore cannot overlap either another
traversal or an ordinary read of the same owner.

## Ranges over `expected` payloads

`expected` observers are ordinary source accessors, so a range expression such
as `result.value()` or `result.error()` uses the general rules above:

```gti
int count(expected<std::string, int32_t> result) {
  mut int32_t total = 0;
  for (auto& byte : result.value()) {
    total += 1;
  }
  return total;
}
```

On a named carrier, including a field or a reference parameter, the accessor
returns a checked reference tied to its receiver, and the loop retains that
reference as its owner. On a mutable carrier, a loop that requests mutable
elements selects the mutable accessor and a read-only loop selects the
read-only one, so nested read-only loops over the same carrier are valid (see
[accessor pairs](static-semantics.md#36-calls-and-overloads)). A fresh result
such as `make_result().value()` selects the consuming accessor and transfers
the owned payload into the ordinary owned range temporary. The extraction's
wrong-state failure, `GTI-R0009`, occurs before the loop starts. While the
traversal is live, replacing or mutating the carrier is rejected as for any
other borrowed owner. No part of this is specific to `expected`; a
user-defined carrier with the same accessors behaves the same way.

## Mutable structural protocol

`for (mut T& value : range)` and `for (mut auto& value : range)` request
mutable iteration. A fixed array needs no public members, but an lvalue array
must itself be mutable. A nominal class must provide all of the read-only
sentinel/comparison/increment relationships above plus:

- exact zero-argument `begin_mut()` on a mutable receiver;
- an iterator that carries the returned mutable owner dependency; and
- mutable `operator*() mut` returning exact `mut T&`.

The compiler holds one exclusive range loan for the complete traversal and
creates one mutable child element loan per iteration:

```gti
for (mut auto& value : mutable_range) {
  value = replacement;
}
```

See [`examples/065-mutable-ranges.gti`](../../examples/065-mutable-ranges.gti)
for fixed-array and `std::vector` mutation in one runnable program.

The element child ends before `continue`, increment, `break`, `return`, normal
cleanup, or failure cleanup. The child itself cannot be returned, stored,
captured, or otherwise escape the iteration. The parent excludes every overlapping read,
write, move, drop, or second traversal of the owner while the loop is active;
the child is the sole authorized mutation path. This conservatively rejects
container operations such as `reserve`, `push_back`, and `clear` even when a
particular execution might not relocate storage. It also rejects moving the
owner during iteration. Pointer ranges and other non-array/non-nominal forms
remain unsupported. `std::span<T>` is a nominal source-defined range and uses
the same protocol and owner-loan rules. Moving a named range
into owned loop storage consumes that owner, so later reuse is rejected by the
ordinary ownership rules.

### Keeping a view of an element

The element reference itself ends with its iteration, but a value borrowed from
the element can be kept:

```gti
mut std::vector<std::string_view> views{};
for (mut Box& box : boxes) {
  box.add();
  views.push_back(box.text());
}
```

So can an object that holds the `mut` reference itself, as in
`editors.push_back(Editor(box))`.

The kept value still borrows the range. It blocks three things:

- changing its own element again in the same iteration, or reading it if the
  value holds a `mut` reference;
- changing, moving or dropping the range after the loop, or reading it if the
  value holds a `mut` reference; and
- traversing the range mutably again, including by re-running the loop.

Over a `std::mutable_span`, the kept value borrows the span, so it cannot outlive
that span either.

It does not block the loop from moving on and changing later elements, because
those are different elements. A fixed array's elements always are. A nominal
range's are when its cursor class is declared `[[unsafe_disjoint]]`, as the
standard sequence cursors are. Without that assertion the loop is rejected
(`GTI-S2017`): nothing else in the cursor protocol prevents `operator*` from
returning the same element twice. Map cursors do not carry the assertion,
because their element is a projection stored in the cursor. See
[cursor assertions](ownership-and-lifetimes.md#disjoint-cursor-elements).

`GTI-S2083` diagnoses an immutable owner or a nominal range without the exact
mutable endpoint. Ordinary retained-loan diagnostics diagnose overlapping
access and invalidation attempts.

## Constant evaluation

A range-based `for` executes in a `constexpr` function reached from
`static_assert`, a constant initializer, an array extent or a procedural
macro, using the same plan as at run time. Constant execution runs the
verified MIR of that plan; no separate compile-time loop rule exists.

- A fixed `T[N]` traverses by checked index, by value, by reference or by
  mutable reference.
- A nominal range runs its ordinary `begin()`, `end()` or `begin_mut()`
  members and its cursor's `operator!=`, `operator*` and `operator++`. These
  members, and anything they call, must be `constexpr`; the compiler grants
  nothing by type name. `std::vector`, `std::span`, `std::mutable_span` and
  `std::array` declare their cursor protocol `constexpr`.
- A cursor that stores a reference to its range designates that range during
  evaluation, so mutable traversal writes the range itself. The cursor is
  execution-local and never becomes a published constant.
- `break`, `continue`, `return` and nested loops follow the ordinary control
  flow, and an owned range temporary is destroyed after the loop exactly once.
- A checked cursor operation that fails, such as stepping past the end or
  reading the end position, fails the constant request with that defined
  failure rather than producing a value.

`vector<T>::into_range()` is not yet `constexpr`: its consuming range uses
declaration-default fields and a draining destructor that the constant
profile does not execute.

```gti
constexpr int sum_of_squares(int count) {
  mut std::vector<int> values{};
  for (mut int i = 1; i <= count; i++) { values.push_back(i * i); }
  mut int sum = 0;
  for (auto value : values) { sum += value; }
  return sum;
}
static_assert(sum_of_squares(3) == 14);
```

## Complete-range concepts

`std.iterator` exposes bounded structural concepts for generic code that
wants the complete owner rather than an iterator/sentinel pair:

- `std::input_range<Range>` checks an ordinary read-only range loop, including
  its endpoint, access, lifetime and cleanup requirements;
- `std::range_of<Range, T>` additionally proves the exact readable element
  `T`, either through `T&` or an independent eligible `T` value;
- `std::mutable_range_of<Range, T>` proves the exact mutable `begin_mut()`
  endpoint and `mut T&` dereference; and
- `std::sized_range<Range>` additionally checks an ordinary `range.size()`
  expression through a read-only borrow with an exact owned `std::size_t`
  result.

Fixed arrays satisfy these concepts through their checked indexed range plan;
they do not decay to pointers. Their existing checked `.size()` operation
participates in the size query without a nominal class declaration. A nominal
range satisfies the loop queries through ordinary GTI range semantics, not a
second declaration-only filter. This revises the earlier bounded restriction:
callable generic/constrained endpoints may qualify when ordinary resolution
accepts them. Access, ambiguity, exact element/result types and checked lifetime
rules still apply; a query does not add conversions or native lookup.

The constrained generic body may iterate `Range&`, `mut Range&`, or call the
proven zero-argument `size()` member directly. Symbolic analysis uses private
iterator and sentinel carriers only to prove that body. Concrete instance
analysis replaces them with the selected source declarations or fixed-array
strategy before HIR; HIR/MIR never carry an unresolved public associated type
or delegate range selection to C++.

Fixed-array substitution through `Range&` or `mut Range&` now uses the same
general [fixed-array borrow contract](ownership-and-lifetimes.md#fixed-array-borrows)
as explicit `T[N]&`, aliases, and inferred local references. Exact extents,
read/exclusive access, checked return origins and ordinary stored/captured
borrow lifetimes survive concrete range instantiation. A generic body still
needs its range constraints to prove symbolic operations before instantiation.

`std.functional` similarly provides `std::range_predicate<Predicate, Range>`
and `std::range_operation<Operation, Range, Result>`. They derive the exact
read-only element from the complete range and require one repeatable exact
callable. `std.algorithm` uses these facts for generic whole-range `all_of`,
`any_of`, `none_of`, `count_if`, and `for_each`; generic `fill` uses
`mutable_range_of`. The same source implementations accept application-defined
nominal ranges, standard-library ranges, and fixed arrays. No algorithm or
public range name is compiler-known. See
[`examples/083-complete-ranges.gti`](../../examples/083-complete-ranges.gti).

The bounded concepts intentionally expose no iterator associated-type syntax,
direct symbolic `begin()`/`begin_mut()`/`end()` extraction, range adaptor,
borrowed-range trait, implicit conversion, or invalidation customization.
Generic code should use range-based `for`, or accept already-formed endpoints
under the iterator concepts. Iterator-pair APIs remain available when a client
already owns non-overlapping endpoints. Calling an owner's `end()` while its
exclusive mutable cursor remains live is an overlapping owner read. For an
independent sentinel, capture `end()` first, then acquire `begin_mut()`, or use
a complete-range algorithm. This is distinct from the compiler-verified
endpoint parking of a mutable range-for plan; ordinary source calls do not
implicitly suspend an exclusive borrow.

## Spans and text views

`std::span<T>` is an ordinary source-defined, read-only range over one checked
contiguous owner. `std::vector<T>::as_span()`, `std::array<T, N>::as_span()`,
and `std::string::as_span()` construct a complete span. The span holds a
checked erased owner borrow alongside its internal base address and bounds.
It provides checked indexing, `front()`, `back()`, `first()`, `last()`,
`subspan()`, and structural iteration. An empty span retains its owner even
when there is no element address. Copy and move construction preserve the
shared owner dependency. The view remains bound to that owner for its lifetime.
Vector- and array-backed spans support constant evaluation when their storage
and operations are eligible for constexpr execution.

With `std.span` available, a built-in array `T[N]` offers the same
`array.as_span()` operation. It borrows the whole array, including when
`N` is zero. An array in static storage can back a `std::span<T, static>`.
When that array is `constexpr`, its elements can also be read through the
span during constant evaluation.

### Embedding files as bytes

With `import std.span;`, `embed_bytes("relative/path")` produces a read-only
`std::span<uint8_t, static>`. Its single argument is a string literal giving a
path relative to the GTI file that contains the call. Project paths must stay
within the source file's owning package, including after resolving symlinks.
Direct compilation confines the path to the containing source directory.
GTI diagnoses missing or unreadable files, non-regular files, and paths that
cross those boundaries. The limits are 16 MiB per file and 64 MiB across
canonical inputs per compilation.

The span contains every byte verbatim, including zero bytes and bytes above
127, without a terminator. An empty input produces an empty span. The compiler
reads the file while loading build inputs and publishes the bytes in immutable
static storage. A running executable can use the view without the original
file. A constexpr binding can save the span and use it both at compile time
and at run time.

```gti
import std.span;

constexpr std::span<uint8_t, static> logo = embed_bytes("assets/logo.bin");
static_assert(logo.size() > 0);
```

### String views

`std::string::view()` returns a counted `std::string_view` over the string's
live character prefix. Literal-backed string views remain independent trivial
values. A view produced from dynamic storage is instead tagged at the
expression and binding level with one read-only owner dependency. That
dependency passes through local copies, direct receiver factories, exact
single-parameter relay functions, moves, returns, and drops. It ends at the
proven last use or enclosing scope end of the final retained local view, after
which the owner may be mutated, moved, or dropped. While it is live, every
overlapping owner mutation or movement is rejected. Empty dynamic views follow
the same rules and carry a zero length without requiring an element address.

The original L-RANGE-03 checkpoint was a single-owner read-only slice, not a
permanent limit on nominal carriers. Mutable spans are implemented above;
ordinary carriers may also compose multiple shared/exclusive dependencies and
nominal fields under the current [ownership contract](ownership-and-lifetimes.md).
`std.paired_span` supplies a source-defined two-span indexed/subspan and
checked reference-proxy iteration client. Primitive dynamic text views retain their
narrower one-owner contract and cannot be reseated or stored in fields,
globals/statics, arrays or containers. A view of a temporary owner may be used
immediately within its full expression, but cannot be retained or escape it.
A `std::string_view` parameter is conservatively treated as potentially
dynamic inside the callee; it may be inspected or returned through one exact
read-only parameter summary, but it cannot be retained in another storage
object. These restrictions keep source validity in semantics and preserve the
same owner and transfer facts in HIR and verified MIR. The C++ backend only
represents the already-verified counted view and does not infer its lifetime.

`std.string_view` and its `std.string_view` module (also included by
`std.string`) supply source-defined
counted-text cursors. Member `begin/end`, `cbegin/cend`, `rbegin/rend`,
`crbegin/crend`, common-position endpoints, and positioned cursor factories
retain a checked reference to the view shell and its dynamic owner, if any.
Dereference and indexed access produce independent read-only character values
through the existing counted byte read. They do not reinterpret native byte
storage as GTI-character references. Embedded zero bytes are ordinary elements;
neither forward nor reverse traversal scans for a terminator. Read-only
reference range bindings borrow their per-iteration character value. A retained
cursor cannot outlive a local view shell, even when the view is literal-backed.

These builtin-view member operations are normalized by semantic analysis to
trusted declaration-identity-bound source factory calls. The receiver is the
first ordinary checked argument, evaluated once before written arguments.
Written through a checked `operator->` (`label->end()`), that argument is the
view the selected operator's reference designates.
HIR/MIR use the resolved call and lifetime facts, while editor queries present
the public member signature. No backend spelling recognition grants access.

## Container traversal capabilities

Traversal direction and cursor duplication are independent. Shared cursors
can be copied when their source-defined borrowing contract permits it;
exclusive cursors move rather than duplicate their owner permission.

| Family | Movement | Access |
| --- | --- | --- |
| vector, array, deque, string, spans, resource_vector, arena, SIMD lanes/masks | forward/backward, checked signed positions, reverse endpoints | shared reading; exclusive writing where elements are mutable |
| list, map, set | forward/backward and reverse endpoints | shared reading; exclusive list elements and mapped values, never writable keys |
| forward_list, unordered_map, unordered_set | forward and common-position endpoints | shared reading; exclusive elements/mapped values, never writable keys |
| storage, pool, resource_storage | forward/backward live-slot and reverse traversal | skip vacant slots; retain provider/owner lifetime |
| string_view | forward/backward, checked signed positions and reverse endpoints | independent readonly character values |
| paired_span | checked positioned and reverse proxy traversal | shared references retaining both external owners and physical cursor storage |
| JSON object projections | spans of keys/values and paired member traversal | immutable keys/extent; exclusive value replacement through `values_mut()` |

Random-access movement does not imply contiguous storage: deque positions are
not a contiguous-memory guarantee. Forward-only containers do not acquire fake
reverse operations. Empty end positions are valid but not dereferenceable;
invalid access/movement raises GTI defined failure before changing the cursor.
Queue adapters, owner/result/guard objects and uninitialized carriers are not
automatically ranges. Directory streams retain their recoverable `next()` API.

Vector and resource-vector cursors capture their immutable live-prefix bound
before retaining the checked owner reference. Their whole-owner loan excludes
resizing, owner transfer and destruction, so element writes through an exclusive
cursor cannot invalidate that bound. One-step movement uses the snapshot without
reloading the owner length; dereference and arbitrary signed jumps remain checked
against the actual owner. The snapshot is movement state, not permission to read
vacant or out-of-range storage. A child element borrow from an exclusive cursor
still prevents cursor movement until that borrow ends. On the measured 64-bit
target this adds one inline eight-byte field to each vector/resource-vector
cursor, with no allocation.

### Element references and their container

A shared cursor's `operator*`, `operator->` and `operator[]` return a reference
in the region of the owner the cursor stores, not of the cursor:
`T&<owner> operator*()` in a `cursor<lifetime owner>` class (see
[lifetime parameters](ownership-and-lifetimes.md#lifetime-parameters-and-elision)).
The element therefore keeps the container borrowed rather than the cursor. It
stays valid after the cursor advances, outlives a temporary cursor, and can be
returned through a reference parameter:

```gti
mut auto cursor = values.begin();
int& first = *cursor;      // valid after the advance
++cursor;
int& last = *values.rbegin();
int& largest = *std::max_element(values.begin(), values.end());
int& head(std::vector<int>& values) { return *values.begin(); }
```

While such a reference is live the container cannot be mutated, moved or
destroyed, and an element of a local container cannot be returned. The
vector, resource_vector, deque, list, forward_list, string, span, arena, SIMD
lane and mask, map, set, unordered_map, unordered_set and sparse storage/pool
cursors follow this rule. So do `std::span`'s `front()`, `back()`, `at()` and
`[]`, which name the span's `source` region. Two cursors keep cursor-tied
results:
- `paired_span`, whose proxy element lives inside the cursor;
- `array`, which can hold ownerless text views: an owner-region yield of a
  `std::string_view` element is not yet lowered correctly, so the array cursor
  keeps its cursor-tied result until that is fixed.

Exclusive cursors (`begin_mut()`, `mutable_span`) keep results tied to the
cursor. A mutable `*it` can be repeated at the same position, so a
container-tied `mut T&` would let two dereferences alias. A user-defined
cursor gets the same behaviour by declaring a lifetime parameter for the owner
it stores and naming it in its dereference result. Elision alone ties a method
result to the receiver.

## Generic iterator contracts

`std.iterator` exposes the implemented operator subset to generic functions
without making an iterator inherit a category base or teaching the compiler a
public library name:

- `std::input_iterator<I>` proves read-only checked-reference, independent
  copyable-value or [cursor-region](#cursor-region-yields) copyable-carrier
  dereference and mutable prefix increment; ordinary parameter
  ownership separately checks whether a
  particular iterator expression can be transferred into an algorithm. The
  carrier case reads the reflected declaration fact
  `std::meta::method<I, N>().result_outlives_receiver()`;
- `std::sentinel_for<S, I>` proves exact public read-only
  `bool I::operator!=(S&)` or `bool I::operator!=(S)` with copyable `S`;
- `std::output_iterator<I>` proves mut checked dereference returning a mutable
  reference plus mutable prefix increment, and `std::writes_to<I, T>` refines
  the mutable referent to exactly `T`;
- `std::bidirectional_iterator<I>` composes `forward_iterator` with public
  `void operator--() mut`, and `std::random_access_iterator<I>` further adds
  `void operator+=(std::ptrdiff_t) mut` and
  `void operator-=(std::ptrdiff_t) mut`;
- `std::bidirectional_cursor<I>` and `std::random_access_cursor<I>` prove the
  same movement operations without requiring cursor copies. An exclusive
  output cursor may move backward or jump while remaining noncopyable;
- `std::subscripts_to_mut<I, T>` proves
  `mut T& I::operator[](std::ptrdiff_t) mut` for exactly `T`, the positioned
  write contract that keeps one exclusive cursor over a whole range;
- `std::sized_sentinel_for<S, I>` composes `sentinel_for` with read-only
  `std::ptrdiff_t I::operator-(S&)` or `std::ptrdiff_t I::operator-(S)` with
  copyable `S`. Subtraction follows conventional left-minus-right traversal
  coordinates: a forward iterator before its end has a negative difference;
  reverse coordinates count in the reverse direction. `std::distance(first,
  last)` instead reports the number of forward increments to a reachable
  later sentinel, which is never negative. A difference outside `ptrdiff_t`
  raises defined invalid-container-argument failure rather than narrowing or
  overflowing.

`std::advance`, `std::next(it, n)` and `std::prev(it, n)` make one checked
`+=` or `-=` when the cursor declares the jump operations of
`std::random_access_cursor`, and otherwise step one `++`/`--` at a time.
`std::distance` likewise answers with one subtraction when the sentinel
satisfies `std::sized_sentinel_for`, and otherwise counts. The selection is
structural, so an unrelated user cursor that declares these operators takes
the same path as a standard container cursor. The results are the same
either way; a jump validates the whole move before changing the position,
where stepping fails at the first invalid step. A start past a sized sentinel
has no forward count and raises defined invalid-container-argument failure.

`std.numeric` additionally defines `std::accumulates_into<I, T>`, proving
that read-only dereferencing `I` has exactly the readable element `T`.
These source concepts are implemented over private declaration-identity-bound
structural capabilities and are consumed through trailing `requires` clauses.
They are rechecked for every concrete generic instance; C++ iterator traits,
concepts, and overload resolution are not consulted.

These checks establish the available operation and ownership shapes, not a
proof of arbitrary user-written method bodies. A multipass range must preserve
independent positions when a shared cursor is copied; a random-access
implementation must provide constant-time positional movement. Standard-library
cursors are tested for those behaviours and their traversal costs. Merely
declaring the operators does not make a user-defined cursor satisfy the
behavioural or complexity promises. Reverse traversal is a direction, not an
additional movement category, and random access does not imply contiguity.

The first ordinary library clients are the default and operation-based
`std::accumulate` overloads, homogeneous `std::inner_product`, and unary
`std::transform_reduce`. They accept exact input iterator relationships while
keeping the accumulator and operation results numeric and homogeneous. The
operation overloads use confined callables whose exact result is supplied by
the accumulator assignment or a typed intermediate. GTI's current
`transform_reduce` is deterministically sequential and invokes its transform
and reduction operations once per element from left to right; unlike C++, it
does not permit reordering. The implemented predicate and reduction algorithms
retain each callable by value in one confined mutable local. They may invoke it
zero or more times, so both read-callable and mut-callable targets are valid,
while a consuming once-callable is not. Numeric operation state can affect the
current reduction but is not returned to the caller, and the element,
intermediate, and accumulator types remain the same exact `T`. This establishes
a bounded homogeneous numeric algorithm surface. Complete-range concepts and
source-composed iterator categories are implemented separately; heterogeneous
accumulation and the full C++20 ranges model do not follow from this contract.

`std.algorithm` additionally defines the ordinary iterator/sentinel
`std::find`, `std::count`, and `std::for_each` cluster. All three accept an
`Iterator` and a potentially distinct `Sentinel` under exact
`input_iterator`/`sentinel_for` requirements. `find` and `count` also require
exact `dereferences_to<Iterator, T>` and `equality_comparable<T>` facts. They do
not use implicit conversions, C++ traits, SFINAE, subsumption, partial
specialization, or public-name recognition.

`find` returns the final iterator by moving the exact `first` parameter. For a
borrow-carrying concrete iterator, that declaration-linked move selects
`first`, rather than an unrelated sentinel or other read-only carrier, as the
return owner. Mixed return paths rooted in different parameters remain
ambiguous and are rejected. `count` returns an independent `ptrdiff_t`.

`std::copy(first, last, output)` is the first writable-output client: the
source side uses the input/sentinel contract and the destination uses
`std::output_iterator`. Every destination write remains checked at the access
itself. The current API deliberately returns `void`; it does not publish an
advanced destination cursor or introduce a new return-origin contract. The read-only vector
cursor additionally implements the bidirectional, random-access, and
sized-sentinel operator sets, so `std::prev`, signed `std::next`, in-place
`+=`/`-=` movement, and `cursor - sentinel` distances are ordinary generic
code over it.

`std::fill` accepts any exact `mutable_range_of<Range, T>`.
`std::transform`, `std::reverse`, and `std::sort` still take the owning
`std::vector<T>` directly. These whole-owner forms exist because the
iterator-pair spelling would either need a read borrow of the owner while its
exclusive mutable cursor is live (`values.begin_mut()` followed by
`values.end()` in one call), plus the exact output/position and return contracts
of a generalized algorithm. Retained mutable cursors are already supported. Each form keeps one
exclusive borrow for the whole rewrite and names the element type for locals.
`reverse` and both sort forms use checked indexed swaps and require
`std::relocatable`, not copyability or move assignment. They borrow elements
read-only for comparisons and never clone them or move out an exposed element.
`transform`
instead borrows each source element, obtains an owned same-type result, and
moves that result into the existing destination element. It requires
`std::movable`, supports move-only resources and strings, and never moves from
the source. Overlapping whole-owner access is rejected; an undersized
destination fails at the checked write after evaluating that element's mapper.

Both `std::sort(values)` (using `operator<`) and `std::sort(values, compare)`
use iterative introsort with O(n log n) worst-case comparisons and fixed-size
auxiliary storage. The latter retains one owned repeatable comparator throughout. The comparator
must supply a strict weak order. Neither overload promises stability; equal
elements may be reordered. This does not change the stable node-container
sort contracts. Source comparisons, checked element accesses and cleanup keep
their ordinary deterministic evaluation/failure behavior; a failed comparison
does not roll back preceding permutations.

The iterator-pair `for_each` invokes its by-value callable zero or more times
with the exact dereference result, then returns that same callable through one
final `std::move`. A checked-reference yield may bind the read-only element
reference or copy an eligible element into a value parameter. An independent
value yield requires an exact value parameter; it does not permit an ordinary
reference parameter to bind the temporary. The indirect predicate/operation
constraints retain this distinction and diagnose a mismatch at the requesting
call. Whole-range algorithms instead use their checked range-for binding:
an independent value is materialized for that iteration and can supply a
read-only element reference to the confined callback.

The invocation contract remains confined and repeatable; exact-return
transport is a separate ownership fact. A mutable generic callable parameter
can select either read-only or mutable `operator()` with the matching element
signature, but not a once-callable or a value-returning/mismatched overload.
A named callable must be passed with
`std::move`, must be movable, and cannot store references, tracked borrowed
state, or raw pointers. The returned value preserves the exact concrete
callable type without erasure.

## Current boundary

This layer establishes syntax, protocol resolution, explicit HIR provenance,
MIR control flow, and replaceable-backend call targets. It is enough for
self-contained iterators and sentinels, including generic virtual operator
contracts.

Source-defined container iterators retain read-only or mutable owner
references through GTI's stored-reference class contract. Constructor
and method results carry the owner dependency through semantics, HIR, and MIR.
A free function or static factory may now return a cursor or view derived from
one eligible read-only parameter. The dependencies survive ordinary calls,
concrete generic carrier relays, explicit moves, returns, and drops. An
iterator explicitly created before an ordinary source `while`, body-first
`do`/`while`, or classic `for` stays active across backedges and ends at the
loop's unified exit. This permits owner invalidation after that loop while
still rejecting it in a body that may iterate again. It supports read-only
owner-tied iterators and small factory-built views without a public
compiler-owned cursor or raw pointer. The source-defined `std::string`
exercises this path: its
iterator retains an ordinary read-only borrow of the source-defined prefix owner
while the compiler remains unaware of the public container and iterator names.
The source-defined `std::vector<T>` uses the same iterator path. Its
read-only iterator carries an index plus a read-only storage borrow. Its
`begin_mut()` endpoint returns a separate mutable iterator carrying an index
plus the exclusive storage borrow, and mutable dereference uses checked
storage access. Neither iterator exposes an address or unchecked cursor. An
active mutable range therefore blocks reserve, push, clear, movement, and
other overlapping owner operations under the retained-loan rules.

Each range statement additionally has a compiler-owned semantic/HIR/MIR plan
with exact owner, range, iterator, sentinel, element, operation, access, loan,
parent/child, loop-edge, and cleanup identities. Multiple non-overlapping
loops retain separate plans. Fixed arrays use the indexed plan directly and
need no public `begin()` or `end()`. The MIR verifier rejects an access-mode
widening, a mutable child detached from its exclusive parent, an escaping
element loan, an inconsistent array strategy, a mismatched owner/drop, or a
broken condition/body/increment/cleanup cycle before backend admission.

Mutable spans and their shared/subspan projections use the retained-loan rules
described above. Pointer decay and independently splittable disjoint mutable
views remain outside that surface. Mutable iteration currently uses
conservative whole-owner invalidation exclusion rather than a public
container-specific invalidation trait. Confined generic `void` operations,
Exact `bool` predicates, exact context-supplied non-reference value results
without tracked borrowed state or lambda identity, and proven forwarding
through other confined callable parameters are available for algorithm
callbacks. Direct composition of open callables such as `outer(inner(value))`
also resolves the intermediate value from the selected concrete callable;
it need not have the outer function's result type. `std.functional` exposes
those same read/mut/once facts as public
unary, binary, and iterator-aware predicate/operation relations, so invalid
targets fail before concrete body reanalysis. Result
inference through `auto` and borrowed callable results remain outside these
bounded open-callable contracts. One exact-return transport may be combined
with repeated direct invocation when every reachable return moves that same
callable parameter. These confined algorithms do not themselves grant escape;
the separately implemented exact owned generic transport and source-defined
owning wrappers have their own [callable ownership contract](ownership-and-lifetimes.md#exact-generic-callable-transport).
The bounded
input-iterator, sentinel, exact `dereferences_to`, lifecycle
`copy_constructible`, and source-composed `forward_iterator` capabilities are
implemented. `std::string(first, last)` uses the input family in an ordinary
constructor-local generic declaration and copies the selected character range
without retaining either iterator. Read-only string and vector cursors may be
copy-constructed: each copy has an independent position while retaining the
same shared owner loan. They remain non-assignable, and the exclusive
mutable vector iterator remains non-copyable.

`std::binary_search(first, last, value)` is the first forward-iterator client.
It measures the range with `std::distance`, then copies and advances cursors
to select midpoints. A possibly distinct `last` remains an immutable sentinel.
Iterator subtraction and jumps are used when the cursor provides them but are
not required. The algorithm performs logarithmic comparisons; cursor movement
is logarithmic for a jumping cursor with a sized sentinel and linear
increments otherwise. It requires the input to already be sorted according
to `operator<`. Whole-range `all_of`,
`any_of`, `none_of`, `count_if`, `for_each`, and `fill` use the structural
complete-range concepts above. `transform`, `reverse`, and comparator `sort`
remain bounded to `std::vector` while their additional output, movement, and
random-access complete-range algorithm contracts are not yet supplied. The
movement and output cursor concepts themselves are public. Public
invalidation capabilities also remain absent; ownership conservatively
protects the whole owner during iteration.

### Searching and rewriting containers

`std.algorithm` also supplies whole-range `contains`, `count`,
`is_partitioned`, `replace`, and `replace_if`. They work with structural
user-defined ranges as well as fixed arrays and standard containers. A value
needle is an exact readable `T&`; bind scalar needles to a local first rather
than relying on C++ temporary-to-reference conversions. Associative containers
keep their key-based member `find` and `contains`; generic algorithms perform
linear sequence traversal and do not substitute for tree/hash lookup.

Iterator/sentinel algorithms include `contains`, `is_partitioned`,
`partition_point`, `adjacent_find`, `search`, `search_n`, `find_first_of`, `lower_bound`,
`upper_bound`, `min_element`, `max_element`, `is_sorted`, and
`is_sorted_until`. `equal`, `starts_with`, and `lexicographical_compare` take
four endpoints, checking both sequence boundaries. Empty patterns match at
the start; missing searches return the exhausted first cursor; empty extrema
return that same cursor without dereferencing it. Extrema keep the first
equivalent element. Bounds require an already sorted sequence and use
logarithmic comparisons, with movement costed as for `binary_search` above.
Subsequence search is the ordinary
quadratic worst-case algorithm, not an allocation-backed optimized search.

`partition_point(first, last, predicate)` returns the first false element in a
range partitioned into a true prefix and a false suffix, or the exhausted
cursor when every element satisfies the predicate. It requires a forward
iterator, an exact sentinel and a repeatable exact-`bool` indirect predicate.
It makes no predicate calls for an empty range. Input need not be sorted, but
must be partitioned for that predicate.

`lower_bound`, `upper_bound` and `binary_search` also accept a final comparator:
`std::lower_bound(first, last, key, compare)`. The comparator receives two
read-only references to the exact element/key type and returns exactly `bool`;
it supplies ordering without requiring the element's `operator<`, equality,
copy construction or assignment. Lower bound partitions on
`compare(element, key)`; upper bound partitions on `!compare(key, element)`.
Binary search requires a sequence sorted under the comparator's strict weak
order and tests equivalence under that order, not element equality. Thus an
application may search records by one field or use descending order. This
slice does not supply heterogeneous key types or projections.

These queries retain one owned predicate/comparator, accepting read-callable
or mutable-callable targets but not consuming once-callables. A named move-only
target must be explicitly moved; it is not copied or recursively re-created.
The implementation uses O(log n) predicate/comparator calls (binary search
adds one final equivalence check) and constant auxiliary cursor storage, with
no query-owned allocations or element copies. A cursor with checked
`+=`/`-=` jumps over a sized sentinel measures the range with one subtraction
and moves with O(log n) jumps and no increments; a jumping cursor over an
unsized end counts the range once, then jumps. Any other forward cursor makes
O(n) forward increments, at most three passes over the range.
Bounds and partition point advance and return the original first cursor,
preserving its owner dependency. Defined failure in a callback or iterator
operation performs ordinary deterministic cleanup, including the retained
callback. The sorted/partitioned preconditions are not dynamically validated;
without them, the query result is not promised to identify the requested
boundary or membership. This does not authorize undefined native behavior:
all cursor accesses still obey their checked protocol.

See [`examples/139-ordered-search.gti`](../../examples/139-ordered-search.gti)
for sorting and searching application records with the same custom order.

`copy_if`, `copy_n`, `replace_copy`, `replace_copy_if`, `remove_copy`, and
`remove_copy_if` write into pre-existing output elements and return `void`,
like the existing `copy`. They neither resize the destination nor move from
the source. Writes require valid copy assignment; move-only elements must be
handled through an explicit ownership-aware operation. Checked destination
access reports exhaustion, and `copy_n` also checks source access. Predicates
are confined, repeatable, exact-`bool` callables. Comparison-only algorithms
check the concrete element operators during instantiation; input-iterator
capability alone does not promise that arbitrary element pairs compare.

Read-only `list` iterators support bidirectional traversal; `deque` and
`array` iterators additionally support signed jumps and sentinel distances.
Set key iterators support forward algorithms. `array`, `list`, and `deque`
provide `begin_mut()` for mutable range-for and confined output algorithms.
The cursors borrow their owner and expose no raw pointer or array decay.
Retaining a search result keeps that owner borrowed: mutation, movement, and
destruction cannot invalidate it. Array/list/deque mutable cursors can also be
bound locally under the existing nominal stored-reference rules, retaining an
exclusive owner borrow; they cannot escape a local owner. Vector cursors also
support this local and by-value algorithm transport (`tests/ui/borrow/mut_cursor/`),
preserving the caller's exclusive storage loan rather than borrowing the
parameter shell. Copying an exclusive cursor and overlapping owner access
remain rejected. This slice adds neither
iterator reseating nor paired mutable subranges.
Iterator-returning search still uses explicit endpoints, not a
whole-range overload with an inferred associated iterator return type.
