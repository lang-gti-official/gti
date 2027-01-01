# Ownership, References, And Allocation

Status: Current implemented ownership and lifetime contract.

GTI exposes explicit ownership separately from its bounded raw-pointer escape
hatch. Raw pointers exist for native interoperation and audited low-level
wrappers, but they own nothing and never replace the language's move, borrow,
or deterministic cleanup rules. Source-level `new` and `delete` remain absent.

## Public Ownership Surface

An initialized local `auto& name = expression;` requests a read-only checked
reference with an inferred exact referent type. `mut auto&` requests mutable
access without upgrading a read-only initializer. Both use the explicit
reference contract: the same owner/place dependencies, reborrow restrictions,
last-use endpoints, escape checks and cleanup obligations apply. Only the
written type is inferred; ownership is not. Fresh owned temporaries cannot
initialize a retained reference, while a temporary `expected<T&, E>` may
publish a borrow of its stable external owner through `?` or `.expect()`.
Plain `auto` remains a value binding and can therefore reject a move-only
copy that `auto&` would validly borrow. Fixed arrays preserve their complete
element type and extents in either spelling.

### Fixed-array borrows

`T[N]&` borrows an existing fixed array for reading; `mut T[N]&` requests
exclusive mutable access. Aliases, inferred local `auto&` bindings, concrete
generic parameters, and checked reference returns use the same rule. Nested
arrays preserve every extent. This revises the former restriction that only
generic range parameters could borrow a whole fixed array.

```gti
void clear<uint64_t N>(mut int[N]& values) {
  for (mut uint64_t i = 0; i < values.size(); ++i) { values[i] = 0; }
}
```

The initializer must be an addressable place of the exact array type. No
element conversion, extent conversion, pointer decay, array copy, or allocation
occurs. A borrow neither owns nor drops its elements. It tracks the original
array place, access mode, parent reborrow, and ordinary last-use endpoint.
Existing owner/element accesses must respect that loan; a mutable reborrow
cannot upgrade a read-only parent. A result must satisfy the ordinary checked
return-origin contract and cannot expose a local or temporary array.

Indexing retains the existing fixed-array bounds rules, including defined
runtime failure for an out-of-range dynamic index. The extent is part of the
type, not an additional runtime length field. Borrowing establishes no stronger
alignment than the array already has. This facility does not introduce dynamic
slices, raw-pointer-to-array conversion, or a vectorization guarantee.

LLVM implements this capability. The comparison C++ backend reports
`GTI-B0003` for explicit fixed-array reference parameters in generic signatures;
its existing `Range&` substitution support is unchanged.

See [the sensor-buffer example](../../examples/182-bounded-array-borrows.gti).

The implemented unique ownership surface is:

```gti
import std.memory;

std::unique_ptr<Entity> entity = std::make_unique<Entity>(arguments);
std::unique_ptr<Base> erased = std::upcast_unique<Base, Entity>(
    std::move(entity));
```

These names are standard-library API, not keywords. The current implementation
defines `std::unique_ptr<T>` as a nominal GTI class in
`stdlib/std/detail/memory_core.gti`, re-exported by `stdlib/std/memory.gti`;
application source imports it with
`import std.memory;`.
Its private field is a compiler-defined owner capability, while dereference,
member access, boolean conversion, null comparison, movement, and destruction
use the ordinary class, operator, and lifecycle systems.

`std::make_unique<T>(arguments)` is a variadic GTI standard-library function
that forwards into the private allocation capability and returns the nominal
wrapper. It uses ordinary generic overload resolution and is not a compiler
intrinsic. Typed HIR monomorphizes its concrete callable instance and validates
the nested allocation and constructor call, reporting both the stdlib body and
the application instantiation site when that use is invalid. The backend invokes
the resolved stdlib function rather than replacing the public API with a backend
allocation call. `std::make_shared` is also implemented, with explicit strong
cloning and read-only shared pointee access as described below.

Scalar allocation admits the fixed-width integers, `float`, `double`, `bool`,
`char`, plain enums, raw pointers, `nullptr_t`, and named native callbacks.
One initializer must have the exact pointee type; allocation introduces no
implicit numeric or callback conversion. With no initializer, integers,
floating values, booleans, and characters become zero, and raw pointers become
null. Plain enums, `nullptr_t`, and callbacks require an explicit value under
their existing GTI initialization rules. Allocating a raw pointer owns only the
stored pointer value, never its pointee, and does not relax raw-pointer or
reference restrictions. Arrays and other compound scalar-like values are not
admitted by this allocation slice.

`std::upcast_unique<Base, Derived>(owner)` is an explicit, consuming ordinary
stdlib operation. Semantics admits it only when `Base` is a public base of
`Derived` and has polymorphic destruction. The private owner representation is
converted without exposing an address or creating a second owner. Ordinary
calls still perform exact matching: passing `unique_ptr<Derived>` where
`unique_ptr<Base>` is required does not trigger this conversion implicitly.

The safe ownership surface does not provide:

- ownership inferred from a raw `T*` value;
- integer-to-pointer or pointer-to-integer conversions;
- construction of an owner from an address;
- unchecked ownership casts;
- `unique_ptr::release()`;
- source-level `new` or `delete`.

Recursively nested `T*` and `const T*` values and their lexically gated operations are
specified separately in [`raw-pointers.md`](raw-pointers.md). They are
non-owning address values, not another ownership category.

## Capability Layers

GTI's ownership and storage capability model is designed in three layers. The
adopted concurrency model adds transfer/share facts to this same semantic
authority; it does not create a second ownership or borrow checker. The
language boundary is summarized in
[Concurrency Transfer And Sharing](#concurrency-transfer-and-sharing), with
rationale in
[ADR 008](../decisions/008-safe-concurrency-memory-model.md):

1. Ordinary application code uses safe standard-library classes such as
   `std::unique_ptr<T>`, `std::storage<T>`, `std::allocator`, and the first
   source-defined `std::vector<T>`.
2. Public policy is implemented in ordinary GTI over general layout, lifetime,
   checked borrowing and narrow irreducible owner/text capabilities. Sparse and
   prefix slot bookkeeping and allocation policy are source-defined; their
   former private storage engines are retired.
3. Lexical `unsafe {}` permits recursively nested raw-pointer operations
   needed by native wrappers and low-level code without making private
   `gti_internal` capabilities public.

The safe allocation surface is typed and owner-returning. The separate public
unsafe resource-binding and manual-lifetime surfaces define explicit validity,
aliasing, initialization and matching-release obligations; they do not weaken
checked references. C++-style `new` and `delete` are not GTI syntax. See
[raw pointers](raw-pointers.md) for these public unsafe contracts.

Intrinsic capabilities are ordinary bodyless functions declared either in the
implicit prelude when shared across modules or in the one canonical
standard-library unit that owns them. Unique ownership and object-lifetime
operations live in `std.memory`; the public logical-bounds check remains a
shared prelude facility. Prefix allocation and live-length policy are ordinary
source classes, not prelude capabilities. Semantic registration marks only those exact
trusted declarations, and a call receives intrinsic behavior from its selected
`FunctionId`. Reusing the same spelling in application source creates an
ordinary function and grants no compiler behavior. No source attribute,
keyword, or public wrapper name selects an intrinsic.

The private owner, uninitialized-storage, and text-view types
have ordinary nominal declarations in those same owning units. Their selected `ClassId`
receives a compiler-capability kind only for the exact trusted declaration.
Application source cannot enter or alias `gti_internal`; doing so is
`GTI-S2058`, and a same-spelled application declaration never acquires the
private semantic type.

The C++ backend may implement one through C++ RAII or aligned allocation while
a future LLVM backend lowers the same operation differently. HIR retains the
operation without treating its bodyless declaration as a source function to
instantiate. Neither backend representation is part of the source language.

An intrinsic must represent an operation or invariant that ordinary GTI cannot
yet express. It may retain private bookkeeping needed to validate that
operation, but it must not expose library policy. Logical container size,
growth, free-list order, and invalidation belong to nominal stdlib types. The
source-defined sparse-storage owner keeps allocation extent and slot-live state
in ordinary fields and metadata bytes. Its safe methods expose these facts
without exposing raw mutation or allocation addresses. General unsafe typed
lifetime operations and the owner-witness bridge provide the compiler-owned
facts; a bitmap or a particular container's bookkeeping is not an irreducible
language capability.

The unique-owner capabilities used by the wrapper are:

```gti
gti_internal::unique_owner<T>
gti_internal::allocate_unique_owner<T>(arguments...)
gti_internal::unique_owner_borrow(owner)
gti_internal::unique_owner_borrow_mut(owner)
gti_internal::unique_owner_is_null(owner)
gti_internal::unique_owner_upcast<Base>(owner)
```

They provide allocation, checked receiver-tied borrows, and observation of the
handle's irreducible null representation. The upcast operation consumes one
private owner only after semantics proves a public base relationship and safe
polymorphic destruction. The source-defined `std::unique_ptr` operators decide
what null state means for boolean conversion and comparison. These capabilities
do not expose an address, manual deallocation, release, or unchecked
dereference operation.

## Concurrency Transfer And Sharing

The default executable profile is single-threaded. GTI also implements the
ownership facts, process-wide storage policy, owned managed threads, and
ordered scalar atomics with sequentially consistent defaults in its opt-in
concurrent profile. Owner-tied `std::mutex<T>` guards provide scoped
mutex-protected borrows. The unsafe `std.cthread` surface separately provides
registered manual workers, once initialization, manual mutexes, and manual
condition variables. Scoped cross-thread borrows, detach, thread-specific
storage, and arbitrary foreign-thread entry remain unavailable.

For a concrete type `T`:

- **transfer-capable** means that exclusive ownership or access to a `T`,
  including responsibility for its eventual cleanup, may move to another
  thread without violating memory safety or a thread-affinity contract; and
- **share-capable** means that multiple threads may concurrently hold and use
  read-only shared access to the same live `T` while its lifetime is protected.

These properties are independent of copying, movement, ownership kind,
triviality, native layout, and backend traits. A value crossing a thread
boundary must satisfy both the required concurrency capability and its ordinary
construction or move rule. Semantic analysis computes the facts for each
concrete generic instance; HIR preserves them and later operations consume
them. A public wrapper name or emitted C++ type never grants either fact.

Ordinary classes and aggregates derive both facts structurally through every
state-bearing base, field, active alternative, capture, and lifecycle rule.
Recursive nominal values use a cycle-aware greatest fixed point: a type on a
cycle has a capability only if every assumption made to close the cycle then
holds for the type it was made about. Interface-erased
values require an explicit interface capability and proof by every
implementation. Thread affinity is not visible in an integer or opaque-pointer
representation, so a nominal type may safely opt out. Declaring a cleanup body
conservatively denies automatic transfer and sharing; compiler-owned owner and
storage types use explicit generic rules instead. A positive assertion that
overrides a raw-pointer field, cleanup body, structural denial, or native-
resource restriction is an explicit unsafe promise whose author proves all
movement, access, and cleanup behavior.

GTI spells that nominal policy with C++-familiar declaration attributes:

```gti
[[no_transfer, no_share]] class ThreadAffineHandle {
  int descriptor = -1;
};

[[unsafe_transfer]] class ReviewedOwner {
  int* native = nullptr;
public:
  ~ReviewedOwner() {}
};

[[transfer, share]] interface ConcurrentValue {
  int read();
};
```

`[[no_transfer]]` and `[[no_share]]` are safe class/struct opt-outs.
`[[unsafe_transfer]]` and `[[unsafe_share]]` are positive class/struct
assertions and constitute the explicit unsafe proof; they do not require a
surrounding lexical `unsafe` block. `[[transfer]]` and `[[share]]` are valid
only on interfaces and declare requirements inherited by derived interfaces.
Every implementing dynamic type proves each inherited requirement from its
structural facts or an explicit unsafe assertion. A declaration may select at
most one policy for each capability; conflicting, misplaced, or unknown
capability attributes produce `GTI-S2059`.

`[[not_across_await]]` is an independent class/struct attribute: a value of
the class, or of a type that owns one, must not be held where an async
function suspends
([async](async.md#12-values-not-held-across-await)). It says nothing about
threads and combines with the capability attributes.

`[[releases_memory_only]]` on a class or struct says that its destructor does
nothing beyond releasing memory and destroying values of the class's type
arguments. A global of such a type does not receive the `GTI-S2143` warning
([program end](execution.md#the-end-of-a-program)). The attribute changes
no other rule, and the compiler does not check the claim.

An unsafe assertion can instead be conditional on one non-pack type parameter
of the same declaration:

```gti
[[unsafe_transfer(T), unsafe_share(T)]] class ReviewedOwner<T> {
  // Audited ownership, access and cleanup implementation.
};
```

`unsafe_transfer(T)` grants transfer exactly when the concrete `T` is
transfer-capable; `unsafe_share(T)` analogously requires sharing. A false
condition denies that capability, rather than falling back to structural
inference. The attributes do not constrain which payloads can instantiate the
owner: an owner of a thread-affine payload remains usable on its original
thread. Generic uses need the corresponding capability constraint before
assuming the conditional promise holds. The two capabilities are independent.

The author still audits the entire wrapper, including state not named in the
condition, native pointers, movement and cleanup. This is not a compiler proof
of the unsafe implementation. Existing unconditional assertions and explicit
opt-outs retain their meaning; duplicate policies remain errors.

A condition can also be a capability predicate, using the existing constraint
syntax and declaration-bound concepts:

```gti
concept CrossThread<T> = std::transferable<T> && std::shareable<T>;
[[unsafe_transfer(CrossThread<T>), unsafe_share(CrossThread<T>)]]
class ReviewedSharedOwner<T> {
  T* pointer = nullptr;
public:
  ReviewedSharedOwner() {}
  ~ReviewedSharedOwner() {}
};
```

Predicates compose transfer and sharing facts with `&&`, `||`, and parentheses.
Named source concepts and transparent source queries of those facts use the
same declaration lookup as ordinary constraints; their public spelling grants
no capability. Different type parameters can contribute, including a resource
or cleanup policy. A false predicate denies only that capability, so the type
remains usable locally. The single-parameter form remains shorthand for the
matching capability of that parameter.

This profile is monotone: negation, arbitrary constexpr computations, unrelated
traits, and member-expression requirements are not capability predicates.
Keeping the inputs to transfer/share facts preserves the existing cycle-aware
capability calculation and lets MIR independently replay concrete conditions.
Resolution is bounded to 64 nested expansion steps and 256 condition nodes;
unsupported or exhausted predicates report `GTI-S2059`. Conditions do not
establish that an unsafe implementation satisfies its promise.


The prelude exposes `std::transferable<T>` and `std::shareable<T>` as ordinary
public concepts backed by these compiler-owned facts. They constrain generic
code without making transfer imply movement, sharing imply copying, or either
fact imply the other.

The adopted initial rules are:

| Type category | Transfer | Share | Boundary |
| --- | --- | --- | --- |
| fixed-width integer, `bool`, `char`, `float`, `double`, enum, `nullptr_t` | yes | yes | Ordinary scalar semantics still apply. |
| fixed array or value aggregate | structural | structural | Every contained value and lifecycle rule participates. |
| `expected<T, E>` | structural | structural | Both alternatives participate. |
| ordinary class or struct | structural | structural | State-bearing bases, fields, captures, and lifecycle participate. |
| interface-erased value or owner | declared and proved | declared and proved | Method signatures alone grant neither fact. |
| `std::unique_ptr<T>` | structural over pointee and cleanup state | structural read-only observation only | Sharing never permits mutation of the handle. |
| callable value | structural | structural | Capture state, lifecycle, and invocation access all participate. |
| `T&`, `mut T&`, or stored borrowed-state carrier | no | no | The first thread model is owned-only. |
| `T*`, `const T*`, or `void*` | no | no | A reviewed nominal unsafe wrapper may assert a stronger contract. |
| compiler-defined atomic scalar | yes | yes | Its language operation, not representation, provides synchronization. |

`mut` grants mutation through one local access path. It does not mean atomic,
volatile, synchronized, transfer-capable, share-capable, or safe for concurrent
use. Concurrent mutation must be mediated by an operation with an explicit
synchronization contract, such as the implemented `std::atomic<T>` or
`std::mutex<T>` guard.

The executable managed-thread model consumes one exact owned `void()` task
through `std::thread` or one exact owned `Result()` task through
`std::thread_result<Result>`. The callable object, every capture, and any
result returned to the joining thread must be transfer-capable and cross the
boundary exactly once. References, borrowed-state iterators/views, raw
pointers, and borrowed captures or results cannot cross even when a native
lifetime looks long enough. A later scoped-borrow extension requires an
explicit structured join proof, a child loan and suspended parent, cleanup on
every normal and failure exit, and verified reactivation only after child
completion.

In the concurrent profile, namespace globals and static fields must be
immutable and normally require a share-capable type. An immutable
`constexpr std::string_view` global or static qualifies when constant evaluation
produces text stored in immutable program storage. So does a `constexpr` fixed
array or struct value whose only other parts are share-capable, such as a table
of names. A struct with a declared sharing policy, cleanup, a base or a stored
reference keeps the ordinary rule. This applies to the binding
only. Ordinary views, including non-constexpr bindings initialized from a
literal, still fail the type check. The exception grants no transfer or share
capability to the type or an enclosing object.
Ordinary mutable globals/static fields are
ill-formed; synchronized mutation uses an immutable share-capable global atomic
or a mutex. Borrowed-state and raw-pointer globals do not qualify merely by
being immutable. These restrictions do not change
current single-threaded mutable globals. The reference compiler reports
`GTI-S2060` at the process-wide binding when concurrent selection rejects
mutability or a non-share-capable concrete type. Structural aliases and
concrete generic instances use the same resolved type fact; explicit nominal
opt-outs are
reported as related causes when available. A `constexpr` value whose type needs
cleanup is reported with `GTI-S2061` first and does not also receive a
concurrent-profile diagnostic.

## Semantic Foundation

The checked AST retains an `ExpressionInfo` for every analyzed expression. It
records:

- its resolved `SemanticType`;
- whether it is a temporary value or an addressable place;
- whether access through that place is read-only or mutable;
- whether the type is a value, borrow, unique owner, or shared owner;
- whether values of the type may be copied or moved;
- whether the type requires lexical destruction.

Variables, fields, and parameters retain equivalent `BindingInfo`. These side
tables preserve source AST identities. Typed HIR copies these facts into stable
concrete value and binding instances without encoding C++ representation
choices in the frontend.

Class and struct traits are structural over their fields after generic type
arguments are substituted. An aggregate containing `storage<T>` or another
move-only aggregate is therefore itself a move-only lexical owner. Its copies
are rejected by GTI semantics, `std::move` transfers it explicitly, and its
use-after-move state is tracked through control flow. Copyable aggregates remain
ordinary copyable values.

Borrowed references, unique owners, strong shared owners and weak observers are
source-reachable. Weak observation is not a prerequisite for strong-owner
cloning, movement, checked access and final cleanup.

## References

Reference syntax is:

```gti
void render(Entity& entity);
void update(mut Entity& entity);
```

`T&` is a non-null, read-only borrow. `mut T&` is a non-null, writable borrow.
A reference does not own its referent and cannot be reseated. References cannot
generally bind to temporaries or outlive the storage they borrow. The bounded
call-only read borrow below is not a local or stored reference binding and does
not extend the temporary's lifetime.

### Lifetime parameters and elision

A lifetime parameter names a relationship that the caller must satisfy. It does
not choose a duration, allocate storage, or keep an owner alive. Named regions
use ordinary generic parameter lists; the region of a reference follows its
`&`:

```gti
int&<a> identity<lifetime a>(int&<a> value) { return value; }

int&<a> choose<lifetime a>(int&<a> left, int&<a> right, bool first) {
  if (first) { return left; }
  return right;
}

struct Reading<lifetime data> {
  int&<data> value;
  Reading(int&<data> input) : value(input) {}
  int&<data> get() { return this.value; }
};
```

`choose` permits either input to supply the result. Its callers therefore keep
both possible owners valid while that result is live, even when a particular
implementation always returns the first input. The reference still contains
only its ordinary runtime representation. The compiler checks the relationship
and preserves the complete supplier set through calls, aliases and MIR; regions
are erased at the verified representation boundary.

Ordinary callers infer lifetime arguments:

```gti
int left = 3;
int right = 9;
int& selected = choose(left, right, false);
Reading reading{selected};
```

Local `T&` and `mut T&` infer their regions from checked places and uses. `_`
requests an inferred lifetime explicitly, as in `Reading<_>`. In declaration
signatures, omitted input regions receive separate parameters; an omitted result
region uses the sole eligible input or the method receiver. Ambiguous published
results require a declared relationship.

A result region bound by the function itself names its suppliers: exactly the
parameters whose types mention that region. `int&<a> pick<lifetime a>(int&<a>
first, int& second)` names `first` as the result's only supplier. A region shared by several
parameters, as in `choose` above, names all of them. A body may return a
borrow of any subset of them; callers keep every named supplier borrowed.
A local reference bound to a supplier relays it, also as a call argument:
`Box& local = box; return pass(local);` returns a borrow of `box`'s referent.
A reference binding is never rebound (assigning to it writes the referent),
so the alias keeps the region of the place it was bound to. An alias of
what a stored reference holds (`Box& local = holder.ref;` with
`Holder<a>& holder`) has the region the parameter's type binds for that
reference, `a`, not the parameter's own. A region call passed as the
argument of another, `return pass(same(box));`, is supplied by its own
suppliers. An alias of a local, or of a part the reference's own region does
not cover, supplies no named region (GTI-S2127). A method relays a stored reference or receiver
storage through a local alias the same way.

A by-value result may name several regions, as
`Pair<a, b> make<lifetime a, lifetime b>(int&<a> x, int&<b> y)` does. Each
region supplies only the parts that the result's type stores in it: `first`
holds `x` and `second` holds `y`, as with Rust's
`fn make<'a, 'b>(x: &'a i32, y: &'b i32) -> Pair<'a, 'b>`. Callers keep every
named supplier borrowed while the result is live, so writing `x` or `y` then
is GTI-S2017. The same holds when a part is a container or a nested
aggregate, such as a `std::vector<Guard<b>>` field beside an `int&<a>`, and
for a by-value parameter the body relays into the result
(`Index<a> relay_add<lifetime a>(Index<a> ix, int&<a> y)`): every owner the
parts reach stays borrowed while the result lives and is free once it has
been consumed or has ended. A vector or an optional holding such a result
keeps those owners borrowed while it lives. A reference returned through a
reference parameter given such a vector, as `deep(v)` returning
`v[0u64].plain[0u64].ref()` or `pickown(v)` returning `v[0u64].own` for a
`std::vector<Both<a, b>>& v`, keeps the vector borrowed, and the owners its
elements borrow with it: clearing, moving or replacing the vector while the
reference is used is rejected, as in Rust. A written result region does not
yet release the vector: `int&<b>` for `std::vector<Box2<a>>&<b> v` keeps it
borrowed as Rust does, and so does `int&<a>`, where Rust would let the vector
change while the reference lives. A carrier made from one part,
as `Plain q{p.first}` or `Plain q{mk(x, y).first}`, borrows only that part's
owner. An argument for a region that the result does not name, such
as `c` in `make_with<lifetime a, lifetime b, lifetime c>(int&<a> x,
int&<b> y, int&<c> z)`, stays free. A body may fill each part with any of
that part's suppliers, directly, through a helper or a local, or on any
branch. Filling a part with another region's parameter, or with a parameter
in no result region, is GTI-S2127. MIR checks each return against the parts it
reconstructs. When it cannot follow them, as through another constructor's
by-value parameter (`Wrap<a, b>(Pair<a, b>(x, y))`), it refuses the return
(GTI-S2127). Each region needs a supplier of its own: in
`Pair<a, b> make<lifetime a, lifetime b>(int&<a> x, int&<a> y)` nothing
supplies `b` (GTI-S2127). A result that names a region of its class, `this`,
`static` or `_` beside its other regions keeps the single-region rule, as does
a result holding a `mut` reference: its first region alone supplies it.

A value whose written type names regions flows only into places whose written
regions it outlives, as in Rust. A constructor or call argument, a field
assignment in a constructor, a local initialized from a value of its own type,
and a returned value are each checked against the destination's written
regions. A call's receiver fixes its class's regions only when the method is
`mut`; a shared receiver may be read at shorter regions. What a function or
method body stores in a `mut` place is checked against its declared stores
instead (GTI-S2045).
`Pair<a, b>(y, x)` with `x` in `a` and `y` in `b`, `View<a>(y)` pushed into a
`std::vector<View<a>>` field, and `View<a> v = View<a>(y);` are each GTI-S2127
unless `requires outlives<b, a>` says so. A by-value parameter's parts keep
their written regions: in `f(Pair<a, b> q)`, both `q.second` and
`q.get_second()` are in `b`, so `Pair<a, b>(q.second, z)` is GTI-S2127.

For nested fields, substitute each enclosing type's lifetime arguments.
If `q.second` is a `View<b>` whose
`value` field holds a reference in `b`, storing `View<_>(q.second.value)` in
a `View<a>` requires `b` to outlive `a`. An intermediate local with an
inferred lifetime carries the same requirement.

A region the source does not spell out (elided, `_`, `auto`, a function value or
a parameter pack) is left to the borrow checker.

For the same reason, returning a local reference returns whatever its
initializer may designate. `int& k = either(keep, other); return k;` may
return `other`, so it is checked exactly as `return either(keep, other);`:
every supplier of the call, including one reached through a further alias,
an init-statement binding or a nested call, must outlive the result's region
(GTI-S2127). With an elided result region, each must be the summarized
parameter, never another parameter or a local (GTI-S2017). Using such a
reference inside the body needs no such proof.

A reference parameter has two kinds of region: the reference's own and those
its referent's type carries. With `Pair<a>& p`, the referent and its value
fields live for the reference's own, elided region; only what the referent
stores in `a`, such as `p.v.value`, lives for `a`. A call result follows its
signature the same way. These all borrow the argument's own storage, so none
of them supplies `a` (GTI-S2127):
- `own_of(p)` for `int& own_of<lifetime a>(Pair<a>& p)`;
- `own_in(p)` for `int&<b> own_in<lifetime a, lifetime b>(Pair<a>&<b> p)`;
- a method result that is elided or written in `this`, such as `p.own()`;
- `relay(p.count)`, and the same forms through a nested field such as
  `o.inner`.

When the argument is a by-value parameter or a local, that storage ends with
the call (GTI-S2017). `pick(p)` for `int&<a> pick<lifetime a>(Pair<a>& p)`
does supply `a`, and so does `pick(q)` for `Pair<a>&<b> q`. A referent's
regions outlive its reference, as Rust's implied bounds state: `Pair<a>&<b>`
implies that `a` outlives `b`. The same rule applies where a carrier keeps
the reference. A constructor parameter written `int&<a>` needs a reference
valid for the region the constructed type gives `a`, so these are rejected:
- a returned `View<a>(own_of(p))`, directly or through a local carrier;
- `this.held = View<a>(own_of(p))` in a method, when the field `held` is a
  `View<a>` of the class's region `a`.

The check applies wherever such a value meets a written region, not only
where it is returned:
- through parentheses, `std::move` and a comma's right operand, as in
  `return (x, own_of(p));` (a conditional of references or carriers is
  already rejected as a temporary, GTI-S2017, or as a join of borrowed
  state, GTI-S2051);
- through a call returning a carrier, such as `mk(own_of(p))` for
  `View<a> mk<lifetime a>(int&<a> r)`, or `mk(id(own_of(p)))`;
- where a local, an assigned place or an out-parameter writes the region:
  `int&<a> r = own_of(p);`, `View<a> w = mk(own_of(p));`, `out = mk(own_of(p))`
  for `mut View<a>& out`;
- where a call writes an explicit region argument, as in `id<a>(own_of(p))`
  or `View<a>(own_of(p))`, even if the result is never used;
- where a receiver's written type binds the element type, as in
  `out.push_back(View<_>(own_of(p)))` for `std::vector<View<a>>& out`;
- through a lambda's elided result, called through a local as in `g(p)` for
  `auto g = [](Pair<a>& q) -> int& { return own_of(q); };`, or invoked
  where it is written;
- through a generic result `T`, which holds what the callee takes as `T` or
  `T&`: `gid(View(own_of(p)))` for `T gid<T>(T t)`, and
  `gid<View<a>>(View(own_of(p)))`, whose explicit type argument names `a`;
- through a local carrier, which holds its initializer and, when mutable,
  every value assigned to it before the use;
- inside a lambda whose written result names a region of the function it is
  written in, as a function's result is checked:
  `[](Pair<a>& q) -> int&<a> { return own_of(q); }` is rejected.

An element an owning container's subscript returns lives in the container's
storage too: `int&<a> f(std::vector<Box2<a>>& v) { return v[0u64].own; }`
is rejected, while `v[0u64].target`, a reference `Box2<a>` stores in `a`, is
accepted. So does an array element, and the object an owning member points
to: `*p.box` and `p.box->n` for a `std::unique_ptr` member, and the same
through a `std::shared_ptr` or `std::optional`, live in `p`'s own storage.
An `operator*` or `operator->` whose result is elided or written in `this`
designates its operand's storage; one written in a region its class binds,
such as an iterator's, designates what is stored there. A raw pointer's
pointee has no region to check: the unsafe code that dereferences it vouches
for it, as in Rust. An operator or member that a requirement gives a type
parameter designates its operand's storage, as the instance's own does. A
callable whose type writes its result's region, such as a requirement's
call signature, supplies that region.

Any other place the check cannot trace to its storage is rejected where it
meets a written region (GTI-S2127), since callers rely on the region a
signature writes.

Rust rejects each of these forms ("lifetime may not live long enough", or
E0515 for a local).

A method result written in a region its class binds names the receiver's
stored fields in that region. When nothing in the class stores the region,
as in a callable pattern `class Local<R&<result>(R&<result>)>` with
`R&<result> invoke(R&<result> value)`, the parameters written in it are its
suppliers, exactly as for a method's own binder. When the class does store
the region, its suppliers are the union of the receiver's fields stored in it
and every parameter lane written in it, as `choose` names both of its inputs:

```gti
class View<lifetime a> {
  Table&<a> table;
public:
  int&<a> get_or(uint64_t key, int&<a> fallback) {
    if (this.table.has(key)) { return this.table.at(key); }
    return fallback;
  }
};
```

A caller keeps the receiver's stored referents and every such argument
borrowed while the result is live, so writing `fallback` or mutating the
table then is GTI-S2017, and a temporary or local argument cannot let the
result escape. A parameter in another region still cannot supply it. The
body may return any borrow it reaches through a stored reference of that
region: the field itself, a field of a method result on it
(`this.nodes.at(i).value`), or the result of a call whose suppliers it binds
to reference parameters (`pass(this.box)`).
A borrow supplies the region of the first stored reference it crosses, as
the receiver binds it: a `Pair<a, b>` field's `second` holds `b`, and a field
of a base `Base<b>` holds `b`. A borrow through a reference in another
region is rejected (GTI-S2127). An owned carrier field relays what it stores:
with `Cursor<owner> cursor`, `this.cursor.get()` returning `Cursor`'s stored
region, or `through(this.view)` taking a by-value `View<r>`, supplies the
region the field binds there. Such a result
never borrows storage the receiver owns (GTI-S2127): the receiver's own
fields stay owned when reached through a method call, an argument, or a
mutable or consuming receiver. A consuming method may therefore return it,
by reference or as a carrier like `View<a> take() &&`: it outlives the
consumed receiver, as Rust's `fn take(self) -> View<'a>` does. A read-only
result may come from an exclusive stored reference (`mut Box&<a>`): the
caller's owner then stays exclusively borrowed while the result is live, so
any other access to it, reads included, is GTI-S2017. This holds whatever
the method's receiver mode: a shared method such as `int&<a> first()` over
`mut std::vector<int>&<a> v` still relays the exclusive reference. A `mut`
method also keeps the carrier it was called on exclusively borrowed; a
shared method leaves the carrier shared, so its other fields and shared
methods stay usable beside the result; a consuming method leaves no carrier
behind. A class whose cleanup uses its stored references cannot lend an exclusive one this way, since that
cleanup runs after the result exists (GTI-S2022); Rust likewise forbids moving
a field out of a `Drop` type.

A method result written in one of its class's regions is what the receiver
stores in that region, not storage of the receiver. In
`struct Window<lifetime a> { int&<a> value; int&<a> get() { ... } }`, the call
`c.get()` therefore relays exactly what `c.value` does. That holds wherever
`c` lives:
- a by-value carrier parameter (`int&<h> pick<lifetime h>(Window<h> c) { return c.get(); }`);
- a carrier reference (`Window<h>& c`);
- a local carrier initialized from a reference parameter;
- a fresh temporary, as in `int& r = holder.window().get();` or
  `bytes.as_span().first(n)`.

A function whose text result has no written lifetime can return text from any
parameter that could lend it. A reference to a number or a `bool` cannot, so the
result does not borrow it when there is another source:

```gti
std::string_view next(std::string_view text, mut uint64_t& position) {
  position = position + 1u64;
  return text.substr(0u64, position);
}
```

The caller may change `position` while it uses the result. `text` stays
borrowed. The body is checked against the same choice.

A text result can write its lifetime too. It then borrows the parameters that
name it, and a method's receiver may change while the text is in use. Each of
those parameters, and each whose lifetime `outlives` the written one, must be a
text view passed by value or a read-only `std::string&`:

```gti
class Book {
  mut std::string title{"title"};
public:
  Book() = default;
  std::string_view<a> named<lifetime a>(std::string&<a> text) {
    return text.view();
  }
};
```

Returning the receiver's text or another parameter's there is rejected
(GTI-S2045). The body may return a call directly, as in
`return trimmed(text.view());`, but not yet a call whose argument is a local
`std::string_view` that holds the text.

A carrier result in the class region (`Window<a> again()`) relays the same
way. The result keeps that region's external owner borrowed, so mutating the
owner while it is live is rejected. The temporary or carrier itself may end;
of a two-region temporary, only the selected region's owner stays borrowed.

A result written in `this`, or read from a carrier's value field, borrows the
carrier's own storage instead. Through a carrier reference that storage lives
in the reference's region, so returning it under a stored region is rejected
(GTI-S2127). From a by-value parameter or a temporary it does not outlive the
call (GTI-S2017, GTI-S2081). Returning a stored region that is not declared to
outlive the result's region is GTI-S2127, for a method result as for a field.

For a constructed temporary, every constructor argument supplying the selected
stored region must outlive the enclosing function's result region. A second
supplier cannot be hidden behind the first, an explicit class region, or a local
reference bound to the method result. An unrelated region reports GTI-S2127;
function-owned local storage and by-value scalar parameters report GTI-S2017.
This does not constrain an unrelated, unselected stored region. MIR independently
checks every returned owner against the function's supplier contract, including
contracts naming just one formal parameter.

A reference parameter pack follows the same rule lane by lane. In
`int&<a> relay<lifetime a, Args...>(Args&<a>... values)` every lane of
`values` supplies the result, while in
`int&<a> fixed<lifetime a, Args...>(int&<a> first, Args&... rest)` only
`first` does: the unnamed lanes are not retained by the caller, and the body
cannot return a borrow of them. Each named lane keeps its own entry authority
in MIR, so mutating any named argument while the result is live is rejected,
and the ordinary call-site rules reject a pack formed from overlapping
mutable lanes. A borrowed result whose regions are elided still cannot take a
reference pack, since the elided form would not name its suppliers.

A pack may also be forwarded to a fixed-arity overload set,
`return choose(values...);`. The symbolic declaration has no arity, so each
concrete instance selects its exact overload from the expanded lanes
(defaults fill omitted trailing parameters), and a constructor may forward
its class's pack to a base constructor the same way. In a class matched by a
callable pattern `R(Args...)`, a method `R invoke(Args... values)` whose
instance makes `R` a reference or borrowing carrier states that every
borrowing lane of `values` may supply its result. Its symbolic body may
relay a generic callable's reference result there, as in
`return callable(values...);`; each concrete instance checks that the
relayed borrow reaches only those lanes. A call through such a method or
operator binds every lane its instance expands, not only the first. A method's
own region over a pack, `mut R&<a> invoke<lifetime a>(Args<a>... values)`,
relays the same way, including as an interface requirement: an override may
not add a supplier its base does not name (`GTI-S2042`). Because such a result
never comes from the receiver, a mutable one does not need a `mut` receiver.

A type alias may name a reference only when the reference's region is one of
the alias's own lifetime parameters, as in
`using borrow<lifetime a> = Slots&<a>;`: each use, such as
`borrow<a> access<lifetime a>(Slots&<a> input)`, still spells the borrow and
its region. Every other reference alias remains `GTI-S2030`. A receiver-owned result, including an overloaded operator's, is
`int&<this> get()`; a parameter supplier is a region the function binds, also
for a by-value carrier before a value pack
(`int&<a> lane<lifetime a, Args...>(View<a> first, Args... rest)`); protocol
operations and conformances bind regions in their signatures
(`int&<a> get<lifetime a>(T&<a> source)`); requirement results name the
parameter's region (`-> T&<owner>`, `-> Window<source>`, `-> auto<input>`). A
carrier type that declares no lifetime parameter must declare one before its
region can be named.

Eligible private helpers may infer
relationships from their bodies, including mutually recursive helpers; exported
contracts do not depend on inspecting the implementation. Inference does not
upgrade read-only access or manufacture an owner for a raw pointer.

Built-in text equality reads both operands during the expression and returns
only a boolean. Two valid text views can therefore have independent storage
regions; neither region must outlive the other. This comparison rule does not
permit assigning one view to an incompatible lifetime or extending its storage.

In a payload-enum switch label, omitted lifetime arguments and `_` use the
switched value's exact regions, including holes nested inside type arguments.
Explicit named regions, ordinary type and value arguments, and reference access
must still match. The pattern binds payloads from that checked enum instance;
it does not create a new borrow or convert the enum to another type.

Payload construction applies the same checked lifetime conversions as ordinary
initialization. A reference or borrowed value may use a shorter stored region
when its source covers that region and its type permits the conversion. An
inferred payload region can cover the common usable part of several inputs;
all of their storage dependencies remain live. Conversion preserves the exact
variant, ordinary type and value arguments, reference access, and cleanup.
The converted value retains the same possible active alternatives and all of
their owner dependencies. Guard types follow each exact field path, so two
fields can shorten a shared source lifetime independently without confusing
their variant evidence. Returned enum contracts are instantiated for the call;
a prior call's regions do not become part of a cached function-body summary.

When an owning payload retains borrowed state, its dependency remains live
through that payload's cleanup. MIR checks the exact selected payload recipe,
complete source dependencies, and transfer from prepared input cleanup into
the enum's cleanup obligation. Shortening a region changes the checked type
of the prepared value while preserving its source object and cleanup identity.

A stored reference with omitted region receives an anonymous declaration slot.
Distinct fields have distinct slots; constructor binding determines their actual
origins. Recursive declarations whose omitted slots would expand indefinitely
need explicit parameters. Named and anonymous records still obey the same
storage, movement, access and cleanup rules.

`T&<this>` names a method receiver's borrow region. A method returning an
external stored reference can instead name that field's region, as `Reading.get`
does above; the external referent and the temporary or local carrier's storage
have distinct lifetimes. `mut T&<a>` describes exclusive access for a region.
It does not make the referent covariant: nested mutable referent types remain
invariant. An explicit region suffix is not accepted on the restricted move
form `T&&`.

`requires outlives<a, b>` states that `a` covers `b`. Type-outlives requirements
use the same `outlives<T, a>` form. `static` denotes independently proved static
storage, not a request to extend a local or thread-local value's lifetime. Bounds
are proof obligations; writing one cannot make an invalid escape safe.

A raw pointer stores an address, so `outlives<T*, a>` does not require or imply
`outlives<T, a>`, even when `T` contains checked references. The pointee's type
and lifetime metadata still need valid scope and shape. This storage rule does
not justify dereferencing the pointer, restoring a checked reference, or
promoting a pointee reference to `static`; those retain their separate
[raw-pointer and unsafe obligations](raw-pointers.md). Checked references and
owned fields continue to carry their stored borrowing relationships.

A checked borrow of a container also establishes the validity of its stored
fields for that borrow. For example, borrowing `Cell<T>` containing a `T value`
field for `a` implies `outlives<T, a>`. This applies through nested fields, base
subobjects and enum payloads. A type parameter that is not stored, or appears
only behind a raw pointer, supplies no such implication. The derived bound
cannot extend beyond the container's proven borrow region.

Callable signatures can quantify a fresh region for each invocation:

```gti
using BorrowIdentity = for<lifetime a> int&<a>(int&<a>);
```

The invocation's `a` is separate from any fixed region held by a callable's
captured environment. Nested callable requirements remain in their own scope;
they cannot justify a surrounding return or stored reference.

A lambda can retain lifetime facts established by its enclosing reference
parameters. Those fixed facts are checked when the lambda is formed and remain
separate from the requirements of each invocation. For example, a surrounding
`T&<a>` establishes `outlives<T, a>` for a lambda that explicitly uses the fixed
`a`; it does not establish the same promise for an unrelated fresh invocation
region. A disjunctive requirement remains a disjunction inside the lambda.

A typed local copy or move can infer omitted stored regions from its source:
`Reading copied{original}` and `Reading moved{std::move(original)}` preserve
the source's region relationships. Explicit `_` arguments have the same
inference role. Written named or `static` regions remain fixed, repeated slots
must agree, and deleted copy/move policies still apply. A generic type argument
already substituted for `T` is an exact target, not a new omitted-region site.

[Example 192](../../examples/192-lifetime-parameters.gti) demonstrates named
relationships, elided identity, a borrowed record and a projected reference-region
pattern with inferred callers, typed copy/move inference, and a lambda with a
checked fixed environment.
The complete target is [RFC 0004](https://github.com/lang-gti-official/rfcs/blob/codex/proposal-lifetime-parameters/rfcs/0004-lifetime-parameters-and-elision.md).
Implementation of all compositions is still in progress: public generic
callable wrappers whose result region is a callable pattern's region,
callable-pattern lanes that are references to borrowed carriers, and
reference packs that construct borrowed carriers need further integration. Named regions alone do not admit dynamically managed
reference storage; its typed-storage obligations remain the dependent RFC 0003
work.

Written lifetimes also say what a function may store. When a `mut` reference
parameter's type names lifetimes, or a `mut` method's class declares them, the
body may store another input there only if that input's lifetime is one of
them or outlives one:

```gti
void add<lifetime a>(mut std::vector<std::string_view<a>>& list,
                     std::string_view<a> text) {
  list.push_back(text);
}

void wrong<lifetime a, lifetime b>(mut std::vector<std::string_view<a>>& list,
                                   std::string_view<b> text) {
  list.push_back(text);  // GTI-S2127: nothing says that b outlives a
}
```

The input may also be a read-only reference, which lets the body keep a borrow
of what it refers to:

```gti
void keep<lifetime a>(mut std::vector<std::string_view<a>>& list,
                      std::string&<a> owner) {
  list.push_back(owner.view());
}
```

A caller assumes that every store the lifetimes allow happens, whatever the
body does, so a call through an interface is checked too. It can call `keep`
only with an owner it can keep borrowed (`GTI-S2045`):

- its own local, or a field of one, when the list is also its own local; or
- its own read-only reference parameter. If the list belongs to the caller's
  caller, its lifetimes must allow the store as well.

What the list then holds stays tied to that owner. Moving the list, or an
element of it, into a global, a capture, the caller's storage or the receiver is
refused (`GTI-S2045`) unless the caller's own lifetimes declare that store.

A constructor may set its object's fields from what its caller lends the
object: what a reference parameter refers to, or what a by-value parameter
carries, when the construction ties the object to that parameter. A change
to the parameter that stores no new borrow in it, such as bumping a counter
field, leaves what it carries the caller's. So does a change made after the
read. A field may also copy a reference another field already holds, or refer
to immutable static data.

A field cannot keep a borrow of the constructor's own local or of a by-value
parameter itself (`GTI-S2045`): that storage ends when the constructor
returns. Neither can it keep a call's result that may borrow such a parameter.
`int& own_of(Pair<a>& p)` may return a reference into `p`, so
`this.held = Pair<a>(own_of(p))` is refused. `int&<a> pick(Pair<a>& p)`
returns only what `p` stores, so `this.held = Pair<a>(pick(p))` is allowed. A
field also cannot keep what a parameter the object is not tied to refers to
or carries (`GTI-S2045`). An example is `other` in
`K(int&<a> x, int& other)`, whose referent may not live as long as the object.
Rust reports the same store as E0621. Using such a borrow only while the
constructor runs is allowed.

A constructor may copy an initialized field containing shared references into
a local value when every incoming field value has known, available owners.
The copy retains the owners of the value read, including values supplied by a
loop backedge. Replacing the field does not release the local copy's borrows.

An override may keep what it is passed, or a borrow of what a reference
argument refers to, only if its own lifetimes and those of every base method
that can reach it declare that store.

A temporary, a container element, a global, a by-value parameter kept by a
caller's list, a range variable and a `mut` reference are refused.

An input written without a lifetime cannot be stored in a destination written
with one. A destination written without lifetimes is unconstrained, and its
callers still rely on the body.

A method may still keep what its object holds where the object's references
lead, as `flush() mut { this.out.push_back(Guard<a>(this.s)); }` puts a guard
of `s` in the caller's vector. The object's borrows of `out` and of `s` end
with the object, so the vector cannot be read, cleared or dropped after that,
whether `s` was a local, an element (`xs[0u64]`, `xs.front()`) or a pointee
(`*u`) (`GTI-S2017`). A store that an override makes, called through an
interface reference, is not always seen yet (#1422).

A constructor's lifetimes declare stores into the object it constructs the
same way:

```gti
class Idx<lifetime a> {
public:
  mut std::vector<View<a>> items;
  Idx(int&<a> x) { this.items.push_back(View<a>(x)); }
};
```

`x` lives as long as the object, so the body may keep a borrow of what it
refers to, directly or through a `mut` method with that declared store. Each
construction keeps every such argument borrowed while the object is live,
so writing it then is GTI-S2017, and the object cannot outlive a local it
borrows. A parameter with no written region cannot be stored this way
(GTI-S2045), and storing one in another region is GTI-S2127 where the
element is built (`View<a>(y)` for `y` in `b`). Each argument must be the
caller's own reference: an element of a local container
(`Idx<_> idx{xs[0]};`) is GTI-S2045, as for a `mut` method. Such an object
may go into a container, which keeps its borrows: after
`v.push_back(Idx<_>(x));`, `v.push_back(std::move(idx));` or
`v.insert(0, Idx<_>(x));`, writing `x` while `v` may still be read is
GTI-S2017. Package builds check the same declared stores even when the only
calls to the constructor are in a consuming application.

Some constructor stores are still refused:

- A class that holds a reference field directly takes its constructor's
  suppliers from its field initializers, so its constructor body cannot store
  further borrows (GTI-S2045).
- A constructor cannot store a `mut` reference parameter.
- A constructor cannot store an element whose destructor reads the borrow,
  such as a `std::vector<Guard<a>>` element (GTI-S2017). A `mut` method may
  store one.
- A function cannot yet return such an object (`return Idx<a>(x);` is
  GTI-S2017).
- A borrow cannot yet be read through an element such an object stores
  (`idx.items[0].ref()`, or `v.ref()` after `View<a> v = idx.items[0];`, is
  GTI-S2045). Reading a value through it (`idx.items[0].get()`) is accepted.
- Such an object cannot yet be assigned to an existing element or to a
  field reached through one (`v[0] = Idx<_>(x);`, `o.value() = Idx<_>(x);`),
  or passed to a `mut` reference parameter (`std::swap(t, v[0]);`), because
  `std::exchange` or `std::swap` can then move it out of the container
  without its borrows (GTI-S2045). Allocating it
  (`std::make_unique<Idx<_>>(x)`, `std::make_shared<Idx<_>>(x)`) is
  GTI-S2045 too.

This does not yet cover parameter packs, or operations whose stores the
borrow checker does not model. A call of unknown effect is refused
(`GTI-S2127`) only when it receives both a destination and an input that may not
be stored there. An input naming several lifetimes is accepted if any one of
them qualifies. For text, a call whose stores are unknown and that receives both
a mutable destination this body owns (a reference or a `mut` receiver) and a
`std::string_view` or `c_string` borrowing one of this body's owners is
refused (`GTI-S2045`), because the retention it may perform is not
represented. Literal text and text the caller supplied (a parameter's) are
exempt; a callee with declared lifetimes is checked by its lifetimes.

MIR checks every body against signature contracts only, so some programs Rust
accepts are still rejected. GTI is never more lenient than Rust about memory: a
borrow that ends too early or conflicts in Rust is rejected here too. GTI may
accept a signature for which Rust wants a lifetime written out. These programs
are rejected here only:

- A region cannot travel through a type argument: `transform` with a mapper
  returning `int&<static>` is rejected (GTI-S2022), unlike Rust's
  `Result::map` over a `U` that carries a lifetime.
- A relay through more than one stored reference of a by-value carrier
  (`c.referent.next`) is a GTI-S2085 supplier rejection.
- A carrier from a virtual call cannot serve as a temporary receiver
  (GTI-S2081), and a binding that borrows a temporary receiver holding no
  borrowed state is rejected even when unused (GTI-S2045). A temporary
  receiver relays a class-region result only from a read-only method.
- Passing a whole multi-region carrier to a function keeps every one of its
  owners borrowed for the result, even when the result names only one region
  (`int&<b> f(Pair<a, b> p)`); a temporary receiver keeps only the selected
  region's owner.
- A result naming several regions is rejected when it is relayed through a
  recursive call or a virtual call (`return m.make(x, y);`, GTI-S2127): MIR
  has no summary of the self-call or of the dispatched call to check the
  result's parts against. The virtual method itself is accepted, as is a
  pure virtual one in an interface; each override's body is checked against
  its own result regions. Each part of an override's result must borrow
  only from the parameters its base borrows that part from, and the parts
  together from all of the base's: `Pair<b, a>` for `Pair<a, b>`, or `b`
  moved to another parameter, is GTI-S2042. `Pair<b, a>` over `int&<a> x,
  int&<b> y` overrides `Pair<a, a>` over `int&<a> x, int&<a> y`. A virtual
  method's elided result borrows its receiver, so an override may elide the
  `this` its base writes (`std::vector<View>` for `std::vector<View<this>>`)
  or write the `this` its base elides. An
  override that leaves one of the base's suppliers unborrowed is rejected
  too, though Rust accepts it. Relaying
  it through a generic by-value function (`return id(Pair<a, b>(x, y));`)
  or wrapping it in another constructor (`Wrap<a, b>(Pair<a, b>(x, y))`) is
  accepted: MIR follows each part through the callee's own shown flow. A method result naming its class's region
  beside one of its own (`Pair<a, b> both<lifetime b>(int&<b> y)` in `C<a>`)
  is rejected too (GTI-S2085), and so is a result whose `mut` reference
  fields have different regions (`MutPair<a, b>`).
- A carrier whose second part borrows a container element keeps the
  container borrowed while the carrier's binding is in scope, even when the
  carrier is not used again: `Pair<_, _> p = make(x, ys[0]);` or
  `Pair<_, _> p{x, ys[0]};` followed by `ys.push_back(3);` is GTI-S2017.
  With the element in the first part (`make(ys[0], x)`) it is accepted.
- A reference taken from one part of a local carrier with several regions
  (`int& f = pair.first_ref();`) keeps all of the carrier's owners borrowed.
- A borrow conflict inside a generic body is reported for each concrete
  instance, not at the definition.

#### Static text fields

A class field or payload-enum payload written `std::string_view<static>` is a
static text field, as a Rust field of type `&'static str` is. It holds only
ownerless text, and that is checked where the text is written, not where the
value is later stored:

```gti
struct Item {
  std::string_view<static> text;
  Item(std::string_view<static> text) : text(text) {}
};
enum class Declaration { Transform(std::string_view<static> value) };

Item a = Item("literal");                 // valid
Item b = Item(owner.view());              // GTI-S2045
Declaration d = Declaration::Transform(owner.view());  // GTI-S2045
```

Every write of text into one needs the proof that a global store needs: a
literal-backed view, text read from another static text field or other
ownerless storage, or a parameter that then requires ownerless text at every
call. A parameter written `std::string_view<static>` is such a parameter, and so
is a plain `std::string_view` parameter that reaches the field: either way the
function's callers are checked. This applies to constructor member
initializers, default member initializers, designated initializers, payload
construction, field assignment (directly, through a `mut` reference, or in a
method on the receiver), and to a function that returns a fresh value over its
parameter. A static text field never carries a local owner's dependency the way
an [owner-tracked view field](#owner-tracked-view-fields) does, and a
constructor never re-roots a class argument's dependent field into one. Copying
or moving a whole value of the same type needs no new proof.

In return, a value whose text is all in static text fields, directly or
through nested class fields and payloads, holds no borrowed text. It may be
copied out of a borrowed span or reference and stored in a member, a global or
a container, as an integer could:

```gti
void keep(mut std::vector<Item>& list, std::span<Item> items) {
  for (auto& item : items) list.push_back(item);   // valid
}
```

With a plain `std::string_view` field the same copy is rejected (`GTI-S2045`),
because the element might view a local owner. The flag is part of the field's
declaration, so a consumer of a compiled package sees and enforces it.

Only the direct `std::string_view<static>` spelling of a field or payload
qualifies. A static lifetime inside a generic argument
(`std::vector<std::string_view<static>>` as a field), an alias of
`std::string_view<static>`, a `c_string` and any other written lifetime on a
field keep the ordinary text field rules.

### Reference places and endpoints

Assignment targets are checked by their resolved place category and access,
not by whether they are spelled as a variable, subscript, or call. A stable
mutable-reference result supports `owner.slot() = value` and compound updates
such as `(owner.slot()) += value`. The target, including accessor calls, is
evaluated exactly once before the right operand. Ordinary accessor calls
complete at that point: their exclusive result loan remains live through the
store, so an overlapping owner read or mutation in the right operand is
rejected. This does not grant ordinary calls the two-phase reservation used
by checked operator projections. Read-only results, owned value results,
immutable owners, and temporary mutable receivers are not writable targets.
This expression-target slice admits calls (including grouped calls) and
grouping of existing variable, field, index and dereference targets. It does
not add comma/conditional targets or whole-`this` replacement.

References may be parameters and non-escaping local bindings. They require an
addressable initializer, and mutable references require a mutable place.
Method returns may use `T&` when the returned place is derived from `this`.
`mut T&` is also available from a method with a trailing `mut` receiver when
the returned place is writable. The call result is a borrow tied to its
receiver, so it cannot be retained from a temporary receiver:

```gti
T& at(std::size_t index) {
  return this.data.get(index);
}
```

A direct ordinary constructor or by-value GTI call may instead produce a
self-contained class or struct value that is borrowed transiently as one
read-only or mutable method receiver. The compiler materializes one mutable
temporary place, begins the selected receiver borrow after successful
production, ends that borrow after invocation, and retains ownership of the
value until the enclosing full-expression cleanup. This ephemeral capability
does not authorize a stored reference, address, field-assignment target, or
mutable-reference argument. The selected method may be virtual, an override,
the implementation of an interface requirement, or inherited from a base
class: dynamic dispatch still selects the body that runs, the borrow covers the
whole temporary, and a failing override leaves the temporary to the same
full-expression cleanup. An explicit move from named storage does not gain
this fresh-temporary capability. A read-only ordinary
method on a self-contained temporary may return a read-only reference or
`std::string_view` tied to that temporary receiver for immediate nonescaping
use, such as `read(make_owner().get())` or `parse(make_text().view())`.
The returned loan ends before the temporary is destroyed, including when a
later argument or the consuming call fails. Binding that result beyond the
full expression or returning it remains rejected; no temporary lifetime is
extended. Mutable `operator->` and `operator*` on a fresh temporary may project
receiver-tied references, as in `cell.borrow_mut()->add(1)` and
`(*cell.borrow_mut())[0].push_back('s')`. The projected borrow keeps the
materialized receiver alive through its enclosing full expression.

A fresh class or struct containing a statically proven set of stored owner
dependencies may also supply one immediate ordinary read-only or mutable method
receiver, for example `api.auth().create_access_token(...)`. Its producer must
be a directly resolved ordinary GTI constructor or function with an exact
borrow summary. Every owner must have stable storage that survives the complete
expression; the receiver method must return `void`, a non-pointer scalar, or a
fully owned value. References, string views, C strings, raw pointers and native
function values are excluded as results. This is a structural rule for
user-defined services and views, not a special case for any library type.

The compiler retains two distinct kinds of borrows: the carrier's stored
dependencies on its external owners, and the immediate receiver borrow of its own
storage. A call yielding an owned result ends its receiver borrow after
invocation; projected borrowed results retain the carrier through their checked
loan ancestry. The carrier is destroyed at the full-expression boundary after
its dependent loans end, then its stored owner dependencies end. The
same ordering applies to argument failure, method failure, and propagated
errors. Consequently, a later argument of the same call cannot read an
exclusively borrowed owner merely because the immediate service method already
returned, and neither can a later operand while the carrier's cleanup runs code
that may use the dependency. A sequenced operand that completes to a built-in
scalar ends the dependencies of a carrier whose cleanup runs no code, as the
scalar-operand rule later in this section describes.
A mutable method on a carrier with a shared owner dependency may mutate its
own fields; it does not upgrade that shared dependency to exclusive access.

References projected by `operator->` or `operator*` can supply further checked
member and element accesses. A method on that projected place may return a
reference or view for use within the full expression, such as
`cell.borrow()->at(0u64).view().size()`. A reference or view tied to the guard
cannot be stored or returned beyond that boundary. A read guard continues to
supply read-only access. A mutable projection can be an assignment target,
including
`make_guard(owner)->field = value`. The checked access runs once before the
right operand. The guard stays alive through the write and the remainder
of the full expression. A failure unwinds it without committing the store.
An exclusive owner remains unavailable to the right operand. The stored
value must be independent of short-lived borrows. Owned strings and text
literals are allowed. A
carrier whose `operator->` returns one of its class regions supplies its
owner's storage instead and is not limited this way.

This permission does not allow retaining a reference or address to the
temporary, exporting a borrowed result from its method, moving its owner while
active. Read-only temporary reference arguments to source calls and operators
also admit owners materialized in the same full expression: each owner must
have an exact construction and cleanup obligation that outlives the consuming
call and the borrowed carrier's destruction. For example,
`observe(View(Owner().get()))` and
`std::println("{}", path.filename().view())` retain both temporaries until the
expression ends. Generic read-only reference parameter packs apply this rule
to each element, including when forwarding those references to another call.
An owning temporary may also lend to a by-value view argument of a call in
that same full expression. The prepared view is destroyed before the owner if
a later argument fails; after a completed call, the callee has destroyed its
by-value view before the caller destroys the owner. A returned or stored view
cannot extend this borrow past the owner's full-expression cleanup.
Unresolved/native/virtual carrier producers remain excluded. A named carrier continues to use the ordinary stored-borrow
rules below. A factory called on a complete object protects that complete
receiver under its existing borrow summary; this feature does not infer a
narrower private-field origin from the factory body.

Shared, mixed, mutable and cleanup-owning carriers use this same materialized
receiver rule. A read-only call does not upgrade any shared dependency; owned
fields are destroyed before the carrier's external loans end.

A direct ordinary constructor or by-value GTI call may also produce a fresh,
self-contained class or struct value for one exact read-only `T&` argument of
an ordinary GTI function, method, or member operator. A built-in class assignment
returns a fresh copy of its committed destination, and a class conditional
joins the selected arm into a fresh value; both can supply that same call-only
borrow. Each assignment result captures its value before the next argument
runs. A payload enum's alternative,
with or without fields, such as `state::engaged(1)` or `state::empty`, and a
by-value GTI call returning a payload enum produce such a value too, so
`observe(make_state())` borrows the fresh enum for that call. Scalar-backed enum
factories and built-in scalar value expressions use the same call-scoped
temporary storage. Ownerless string literals and counted-text views whose
source producer proves a live external owner use this storage too. That owner
may be named storage or a temporary with a verified full-expression lifetime.
Unknown owners remain rejected. The compiler materializes the
owned value at its written argument position, begins one read loan, evaluates
later arguments, invokes the selected callable, ends the loan immediately
afterward, and retains the value's drop obligation until the enclosing
full-expression boundary. A by-value exact overload remains preferred because
this borrowed form is a fallback viability tier. An explicit
`std::move(local)` of a whole local or parameter is admitted the same way: the
moved value becomes a temporary owned by the enclosing full expression, and the
local is moved on every later path. The permission does not apply to `mut T&`,
local or stored bindings, moves of a projection, native producers, unproven
borrow dependencies, or a callable result that can retain this argument loan.
A result whose complete origin excludes this temporary parameter may retain a
different caller-owned argument.

In an open generic body, a guaranteed free-function or member requirement with
an exact concrete, self-contained owned result permits the same temporary
read borrow. For example, a requirement returning an owning string allows
`format("{}: {}", message(first), message(second))` without named intermediate
strings. Each concrete instance must resolve and validate the actual calls,
including producer dependencies and the consumer's non-escaping loan. The
temporary lifetime, evaluation order, cleanup and mutable-reference exclusions
remain those of ordinary calls above.

A concrete payload-enum construction with copyable, movable, trivial-drop
value traits and no stored borrows supports the same ordinary call-only
read borrow. Its selected alternative remains in the existing temporary
value storage, and its exact full-expression lifetime is checked even though
destruction does no runtime work. Enum factories and owning alternatives use the same lifetime schedule; borrowed
alternatives require separate dependency proofs and remain excluded. This is
an ordinary argument rule; protocol-generated observations use it too.

An unqualified non-static field denotes the same receiver-rooted place as an
explicit `this` projection. Consequently, both `return field;` and
`return this.field;` preserve receiver-tied reference provenance, and a
receiver-tied carrier may be returned from either `field.begin()` or
`this.field.begin()`. Normal lexical shadowing still applies: a local or
parameter named `field` is an independent place and cannot be returned under
the receiver rule.

A free function or static method may return a read-only borrowed result when
every reachable return derives from one eligible read-only parameter. A `T&`
parameter can introduce that dependency. A by-value parameter whose concrete
type is a direct one-owner borrowed-state carrier can only transfer its
existing dependency; it does not create a new runtime borrow. Concrete generic
instances are checked by the same rule, but the declaration must name the
carrier shape: an unconstrained `T` parameter does not gain this capability
from an eventual view substitution. A carrier value return must transfer that
same carrier dependency. A reference return may name only the carrier's one
designated stored referent, with the exact referent type. An ordinary field of
the by-value carrier, a projection rooted in the carrier shell, a projection
beyond the stored referent, or a referent of another type is not evidence of
the external owner and is rejected with `GTI-S2085`. The selected parameter
index is part of resolved call metadata, so callers attach the result to the
argument's owner instead of treating the returned value as independent:

```gti
T& identity<T>(T& value) {
  return value;
}
```

A reference bound by a borrowed payload pattern (`auto&` or `mut auto&`)
derives from the place its switch subject names. When that place lies inside
the selected reference parameter's referent (the parameter, one of its
fields, or a reference alias of either), the binding is a checked projection
of that parameter and may be returned, just as a member accessor returns a
pattern bound inside `this`. A `mut auto&` binding through a `mut T&`
parameter may be returned as `mut T&`. A pattern over a local copy, a by-value
parameter or a temporary does not outlive the call and remains rejected:

Local reference aliases may relay that same caller-owned referent through
arbitrarily nested reborrow chains. For example, a method may bind
`mut int& parent = this.value; mut int& child = parent;` and return `child`.
The local reference slots do not own the referenced field. A chain rooted in
a reference parameter works the same way, including concrete generic calls,
field projections, and accessor results. Shared children retain read-only
access. Returning a borrowed carrier constructed from the child remains
subject to that carrier's existing return contract.

The compiler follows the checked loan ancestry to incoming reference authority
or receiver storage and independently verifies the result's declared owner,
projection and access. Local/by-value storage, temporaries and cleanup-bound
carrier dependencies still cannot escape. Returning a child keeps the borrow
attached to the caller's owner; it does not reactivate that owner's conflicting
access while the returned borrow remains live. Ordinary local reborrows need no
written lifetime arguments.

Nested patterns may relay the same caller-owned referent: a reference binding
to an outer payload is an alias of that payload, so an inner payload reference
can be returned when the complete loan ancestry reaches the receiver or a
reference parameter. An outer binding to a local copy still cannot escape.

```gti
enum class Reading { exact(int32_t value), estimate(int32_t value) };

int32_t& value_of(Reading& reading) {
  switch (reading) {
  case Reading::exact(auto& value): return value;
  case Reading::estimate(auto& value): return value;
  }
}
```

This is implicit single-origin lifetime inference, not a general lifetime
parameter system. Other parameters may contribute ordinary values, but a
returned borrow may not choose between owners or combine dependencies.
Explicit complete dependency contracts for reference-bearing payload enums,
described below, extend this beyond the implicit single-origin form; they do
not infer an unspecified lifetime relation from an ambiguous signature.

**References through owning chains.** The single-origin rule also applies when
safe accessors traverse several exclusive owners before returning an element.
For example, a node may contain an owning link to another node, and a recursive
function taking `Node&` may return an `int&` from a descendant. The mutable form
uses `mut Node&` and `mut int&`. Each recursive call preserves the parameter's
checked origin; the returned reference denotes the selected element, while its
loan protects the original owner. This uses the existing reference and owner
capabilities, not a new annotation or a raw-pointer ownership inference.

While the result is live, the owner cannot be reset, moved, or used to unlink
the chain or obtain conflicting mutable access. Retaining the root object alone
would not suffice: the intervening owning links must remain protected too.
The ordinary whole-origin call contract conservatively protects the root, even
if another element would be disjoint. Last use permits subsequent owner
operations under the existing loan-endpoint rules. Returning a reference into
a local or by-value owner, or retaining one from a temporary owner, is rejected.

This does not prove ownership of arbitrary raw pointers, add shared ownership,
pin storage, or promise a reference-reseating cursor. A raw-pointer container
still needs an audited `unsafe` implementation and, where appropriate,
`std::assume_ref`/`std::assume_mut` to assert the relationship to its retained
owner. The caller's resulting checked borrow does not discharge that unsafe
implementation obligation. See the runnable
[owner-chain example](../../examples/ownership/owner-chain-references.gti).

`expected<T&, E>` applies this same inference to a checked read-only borrow.
The success path publishes the referent together with the receiver, argument,
or global owner dependency; an `unexpected(E)` path publishes no loan. A local
complete result is itself a carrier of that dependency, and `value()` creates
a child read loan rather than copying `T`. Copying, moving, or forwarding the
complete carrier preserves the one dependency, including a by-value
parameter. Fields, globals, lambda returns, mutable reference payloads, and
multiple-owner results remain outside this bounded form. See [Expected values](expected.md#fallible-borrows).

Under the default single-threaded execution profile, a free function or static
method may instead return `T&` or `mut T&` from one exact namespace-global or
non-generic static-field place. Thread-local storage admits the same checked
origin in either execution profile, including a non-generic function-local
`thread_local` declaration whose storage outlives that function call. Every
reachable return must name the same
symbol root and the same field, fixed-index, or dereference projection path.
The function summary retains that place, and each call creates a checked loan
against it. Unsafe raw-pointer dereference remains lexical to the accessor body;
it does not make a successfully checked call site unsafe:

```gti
class Application {
public:
  static mut Application& Get() {
    unsafe {
      return *Application::app;
    }
  }

private:
  static mut Application* app = nullptr;
};

Application::Get().Update();
```

An unretained call-result loan ends at its enclosing full-expression. When its
only use is as the receiver of a member call whose result does not borrow from
that receiver, it ends immediately after that call instead. Independent scalar
reads such as `rows[0].first() == rows[1].second()` therefore execute in source
order without retaining the first subscript loan across the second.

A sequenced operand whose value is a built-in scalar (an integer, floating-point
value, `bool` or `char`) also ends its temporaries' loans when it completes,
provided each temporary carrier holding one runs no code when it is destroyed.
This covers the left operand of `&&`, `||` and the other binary operators, and
the condition of `?:`. In
`guard.get().text_view().size() == 1 && guard.get().grow() == 3`, the `Span`
returned by `text_view()` is still destroyed at the end of the full expression,
but its destruction cannot read the field it borrows, so the right operand may
use the owner again. A carrier that keeps its loan until the full expression
ends, so that a conflicting later operand is still rejected, is one that:

- has a destructor, or an owned field or base with one;
- is lifecycle-bound, such as a lock guard;
- is a closure;
- has a type still open over a template parameter.

The operand also keeps every loan it created when any temporary it leaves runs
code when destroyed and has a type that could hold a borrow, even when no
recorded dependency links that temporary to the borrow. In
`make_guards(o.get().n).size() == 1 && o.set(4) == 4`, where `make_guards`
returns a `std::vector` of guards that read the referenced field when
destroyed, the right operand is rejected. A `std::vector<int>` returned the
same way holds no borrow, so it does not keep the loan.

A borrow the operand stores in a binding, container or other storage lives as
long as that storage, and an operand whose result is itself the carrier keeps
its loan through the operator. The arguments of an ordinary call are not
covered: an earlier argument's carrier still keeps its loan across the later
arguments.

A result retained in a mutable local reference remains live to its lexical scope boundary, so a
second overlapping mutable borrow is rejected even when the first carrier is
otherwise unused. A nested block is the explicit way to end such a retained
global borrow earlier. The concurrent execution profile does not admit this
unsynchronized mutable process-wide storage: its existing `GTI-S2060` rule
requires immutable globals/statics under the sharing policy above until an atomic, mutex, or
guard contract provides synchronization.

Checked loans also protect persistent storage against hidden accesses through
known GTI calls and cleanup. A call's source-body effects retain the exact
storage identity, projected path and read/write authority, transitively through
selected constructors, overloaded operators, helper functions and concrete
generic bodies. An overlapping hidden access conflicts when either access is
mutable. This uses the same structured last-use, branch, loop and cleanup-bound
endpoints as a direct access; merely passing through a helper does not lengthen
or erase a loan. Complete dependencies of source classes, enums, closures and
checked erased references participate in the same rule. A returned borrow stays
protected through cleanup of the returning function's automatic objects and
return-expression temporaries.

Temporary cleanup follows the common full-expression roots, not just discarded
expression statements. Conditions, loop conditions and steps, binding and
constructor initializers, and return expressions use the same producer and
ownership-transfer facts. Moving a fresh result into a destination does not run
its eventual destructor at the initializer boundary. Replacing an already live
object, however, checks its old cleanup at that operation, and a propagating
failure checks cleanup of inputs that have not yet transferred.
If evaluating an argument fails, the abandoned call can no longer use an
earlier reference argument or receiver. That binding alone does not prevent
a destructor from accessing the same global or thread-local storage during
unwinding. Any separate borrow needed by cleanup remains protected.

Destructive movement out of persistent storage is not admitted without a
contract that restores its availability across calls. This extends the existing
global/static move-state boundary to block-local `thread_local` storage and its
projections. Copying and ordinary assignment are distinct operations; this rule
does not forbid updating a live thread-local value.

A GTI invocation without a closed source target set currently cannot run while
such a persistent-storage loan is live. Its explicit reference input is not
itself forbidden, but does not prove the absence of hidden ambient storage
accesses. A future checked effect contract or exact dynamic target set can
generalize that structural boundary. Foreign calls and unsafe raw-pointer
retention continue to use their explicit unsafe obligations, not inferred safe
reference promises.

Thread-local does not mean that its referent can never be read by another
thread. A shared, transfer-appropriate borrow may be lent to a joined scoped
worker while the owner thread and ordinary loan remain alive. Owned task and
result transfer must not let checked borrowed state outlive its owner. Direct
thread-local lookup on a worker denotes that worker's own independent instance;
it does not denote a captured borrow of the originating thread's instance.

The same exact global or static place may be the origin of a
reference-bearing source carrier, such as a class with a reference field or a
payload enum with a reference alternative. A free or static function may return
a carrier whose complete dependency set names that place: for example, a
`lookup<int32_t&> find_global()` that returns `global_value` through an
`implicit` constructor, or `slot::item(global_value)`. Each call creates a
checked loan against that storage rather than against a parameter or local. A
reference-free alternative still carries no dependency, and the single-threaded
profile and same-path rules above still apply.

Retaining a borrow from a move-only receiver prevents moving or replacing that
receiver and calling its mutable methods while the semantic loan remains live.
A read-only loan may have multiple local aliases. Every alias is a carrier of
the same semantic loan rather than an independent hidden borrow, and every
carrier use contributes to one path-aware lifetime. The compiler may end that
loan only after the final reachable use across all carriers.

A mutable local loan may be reborrowed into a distinct mutable or read-only
child loan. The child may itself be reborrowed, and a read-only child may gain
ordinary read-only aliases of its own loan identity. A read-only loan cannot be
upgraded into a mutable child. While any child remains active, its mutable
parent remains live but suspended: exclusive access, moving, or replacing
an overlapping part of the parent or owner place is rejected. An ordinary
reference, including a reference to a borrowed carrier, can still provide
read-only access and further shared children while every overlapping child is
shared: read-only, and neither produced through exclusive access nor derived
from a child that was (see below). This revises the earlier blanket
suspended-parent rejection; an exclusive child still rejects overlapping reads.
Reading a borrowed carrier's physical shell does not itself authorize operations
on its hidden exclusive dependencies: each one the read reaches must be readable
on its own. With `Holder& p = view.peek();` live through `mut View& view`,
`view.h.count()`, `view.tag` and another `view.peek()` are therefore valid,
while `view.h.n = 1`, `view.bump()`, `mut Holder& m = view.h` or passing `view`
to a `mut View&` parameter reports `GTI-S2017`. With `auto& v =
view.items_mut();` live instead, where `items_mut` is a `mut` method whose
result is read-only, even `view.tag`, `view.peek()` and `View& shell = view`
report `GTI-S2017`, so a shared method cannot replace what `v` points into.
Known-disjoint named-field projections remain usable through that parent, and
multiple children may coexist when their accesses are shared or their stable
places are known to be disjoint. Ending a child reactivates exclusive access
through its parent only when no other active child
remains, so the whole parent may be used again after the final child's proven
endpoint. Nested children end from the inside out.

A reference reached through a carrier's stored reference is a reborrow of that
reference. With `mut Outer o{view}`, where `Outer` holds `mut View& v`,
`auto& e = o.v.get().items[0];` stays usable while `o` keeps `view` borrowed.
While `e` is live, the carrier, the referent and its owner are all borrowed.
Moving `o`, passing it to a function or lambda that can mutate it, mutating
anything through `o.v`, or using `view` or its `holder` directly is rejected.
A disjoint field of `o` stays usable. A shared result through a `mut` stored
reference, such as `o.v.peek()`, is currently treated like an exclusive one.
A second read through `o.v` while it is live is rejected even though Rust
accepts it. When the stored reference is shared, as in `mut Reader r{view}`
where `Reader` holds `View& v`, only the referent and its owner stay borrowed:
`r` may be read, moved, passed to a `mut` parameter or have its fields written
while `auto& e = r.v.peek().n;` is live, as in Rust. Assigning to `r` as a whole,
as in `r = Reader(spare);`, is still rejected while `e` is live, although Rust
accepts it. A read through a read-only carrier of another carrier, such as
`w.o.v.peek().items[0]` with `Outer2 w{o}` holding `mut Outer& o`, is still
rejected where it is made, although Rust accepts it. These rules describe a
carrier held in a local variable.

A carrier can also be a field of the receiver. In a method of a class holding
`mut Outer o`, while `auto& e = this.o.v.get().items[0];` or
`auto& e = this.o.v.h.items[0];` is live, passing `this.o` or `this.o.v` to a
function that takes it as `mut`, calling a `mut` method of `this.o` or of
`this`, and growing the vector through `this.o.v.get()` are rejected, because
each could grow the vector through the stored `mut` reference. While `e` comes
from exclusive access such as `get()`, reading `this.o` or `this` as a whole,
such as passing `this.o` to a function or calling a non-`mut` method of
`this.o` or `this`, is also rejected. A shared reference such as
`this.o.v.h.items[0]` allows reads of `this.o` and writes of other fields of
`this`.

A read-only result of a `mut` method reached through a receiver field, such as
`auto& e = this.o.v.items_mut()[0];`, is an exclusive child, as described
below. While it is live, a non-`mut` call that could mutate through shared
mutability such as a `ref_cell`, for example `this.o.v.bump()`, `this.poke()`
or `poke(this)`, is rejected, as in Rust, where the result keeps the `mut`
receiver borrowed.

A result produced through exclusive access is an exclusive child even when it
is read-only. A call or construction produces its result that way when the
result borrows a source read-only from a `mut` receiver, or from an argument
passed to a `mut T&` parameter. While the result, or anything derived from it,
is live, every other access to that source is rejected with GTI-S2017, reads
included, as is any access to a carrier the result was reached through. This
is Rust's rule: `fn items(&mut self) -> &Vec<i32>` keeps `self` mutably
borrowed for as long as the returned reference is used. The rule matters
because a shared method may still change what it reaches. In

```gti
std::vector<int>& items() mut { return this.cell.get_mut(); }
void reset() { std::vector<int> old = this.cell.replace(std::vector<int>()); }

auto& items = store.items();
store.reset();  // GTI-S2017: `items` still points into the replaced vector
```

the shared `reset()` replaces the `std::ref_cell` value and frees the storage
`items` refers to. A result whose last use comes before the next access ends
first, so that access is accepted, and a scalar result borrows nothing.

The fact is attached to the whole result. A source the result borrows only
through a shared input stays shared when the result borrows no other source
read-only through an exclusive one: in `Mixed m{a, b}` with `Mixed(int& read,
mut int& write)`, `a` stays readable while `m` is live. A result that borrows
one source read-only through an exclusive input and another through a shared
input keeps both exclusive. A `mut T&` argument passed to a `T&` parameter is
reborrowed shared. A consuming (`&&`) call borrows nothing from its receiver;
its result keeps exclusive only a borrow the receiver held exclusively, such
as one relayed from a stored `mut Box&<a>`.

A carrier keeps exclusive what it borrowed through exclusive access when it
is passed on: passed by value, stored into another carrier, or inserted into
a container. The outer carrier or container then keeps that source exclusive
while it is live, against every route back to it: the owner itself, a shared
alias of it, a shared reborrow of one of its fields, or passing it to a
function that takes it shared. With `items()` and `reset()` as above:

```gti
struct Keep<lifetime a> { int&<a> e; Keep(int&<a> e) : e(e) {} };
struct Pack<lifetime a> { Keep<a> inner; Pack(Keep<a> k) : inner(k) {} };

Pack p{Keep(store.items()[0u64])};
store.reset();  // GTI-S2017: `p` still holds the element

mut std::vector<Keep<_>> list{};
list.push_back(Keep(store.items()[0u64]));
store.reset();  // GTI-S2017: so does `list`
```

The same holds for a shared call made on, or passed, what exclusive access
returned when its result is assigned, inserted into a container or copied
rather than bound to a new name:

```gti
mut std::string_view sv = "lit";
sv = words.text().view();  // `text()` is a `mut` method
words.reset();             // GTI-S2017: `sv` still points into the text

mut std::vector<std::string_view> views{};
for (Word& w : shelf.words())  // `words()` is a `mut` method
  views.push_back(w.view());
shelf.reset();             // GTI-S2017: so does `views`
```

Such a result is a shared reborrow of the exclusive borrow it came through.
Other shared reborrows of that borrow stay usable beside it, as two shared
reborrows of one `&mut` do in Rust: the loop above may keep reading `w` and
advancing, and `std::vector<Word>& ws = shelf.words(); last = ws[0u64].view();`
may read `ws` again. Writing through that borrow, or using the source any
other way, is still rejected while the result is live.

A borrow counts as taken through exclusive access when exclusive access
produced it, or produced a borrow it derives from: a `mut` method or a
`mut T&` argument, or a stored `mut T&` the carrier holds. A `mut T&`
parameter, or a named `mut` reference, lent to a `T&` parameter or a shared
method is reborrowed shared, as in Rust, so neither its own access nor the
reborrow made through it counts: `kept = Ref(reference.get())` with a shared
`get()` leaves `reference` usable beside `kept`, and `k = wrap(v)` with
`Keep<a> wrap(std::vector<int>&<a> v)` leaves a `mut std::vector<int>& v`
parameter readable beside `k`. When a result borrows several sources, each
read-only source is matched to the inputs that hold a borrow of it, so in
`forward(bump(x), peek(y))` only `x` stays exclusive.

A carrier's reference field reaches outside the carrier. Writing or reading
the carrier's other fields does not touch the referent, but lending the
carrier, or a field that contains the reference, lends the referent too,
with the access the reference grants. So while a result obtained through a
`mut` method on `this.o.v` is live, `this.tally = 2` and `this.o.tag = 3` are
accepted, and `this.poke()`, `helper(this)` and `helper(this.o)` are rejected
when `v` is a `mut View&`.

A view made through an object keeps the storage that the object refers to
borrowed, whichever way the view reaches its variable. `Holder` here holds
`mut std::vector<int>& items`, and `near()` returns a reference into it:

```gti
mut Holder<_> holder{owner};
mut View<_> view = View<_>(other);
if (replace)
  view = View<_>(holder.near());
holder.items.clear();     // GTI-S2017: `view` is read below
return view.get();
```

Whatever else could write through `holder` is rejected in the same place:

- a call that takes it as `mut`, such as `holder.drop_all()` or
  `reset(holder)`;
- a `mut` reference to it or to its storage, as in
  `mut std::vector<int>& items = holder.items;`, including a range loop over
  `mut` elements;
- a lambda that captures it by `mut` reference;
- moving it.

It makes no difference whether the view is initialized or assigned, on one
path or in a loop, passed through a function, made from another view or
through several objects in turn, or an element of a container. Nor does it
matter whether the object is a local, a `mut Holder&` parameter, `this`, or a
field of another object: while a view made through `pack.inner` is used,
`pack.inner.drop_all()` and `reset(pack.inner)` are rejected and
`pack.tag = 2` is accepted. The object may change again after the view's last
use, or once the variable holds a view of something else. Reading the object
beside a read-only view, and writing a field that the view does not borrow,
follow the rules above.

The result of a `mut` method keeps its object exclusively borrowed, as in
Rust, and so does every view made from that result. While
`view = View<_>(store.first());` is used, with `int& first() mut`, even a
shared method such as `store.reset()` is rejected: it could replace the value
behind the view through a cell.

When the compiler cannot tell which input supplied a source, every input it
may have come from counts. An input passed by value whose held borrows it
cannot find counts as exclusive unless its type is a built-in scalar, which
holds none; a consumed receiver is treated the same way. A literal holds no
borrow, and a variable holds what was stored into it.

This exclusive-reborrow slice applies only when the compiler can retain a
stable place: a local or parameter root (including the method receiver), named
field projections, constant fixed-array indices, and checked nominal
dereference projections such as `*owner`. Two such places conflict when they
have the same root and one projection path is a prefix of the other. Different
named fields and different in-range constant elements are disjoint. Dynamic
index selections remain potentially overlapping with every element of their
array. The whole root therefore conflicts with every descendant, while exact
sibling fields or elements do not conflict merely because they share an owner.
Raw pointer provenance, opaque storage sources, and captured storage do not
receive this precise treatment. Namespace globals and non-generic static data
members do have stable symbol-rooted places; a free/static return may expose
one only through the exact-origin rule above.

A receiver- or argument-tied call result preserves the stable place of the
selected source expression, so calls on `parent.left` and `parent.right` remain
disjoint. The current function summary does not infer a narrower field path
from the callee body: a result tied to a call on the whole `parent` protects the
whole parent, even when that particular method returns one field internally.
Return-place transforms through callee-internal projections remain a separate
future contract.

Within one call or construction, receivers and arguments evaluate strictly
left to right under [Execution Section 4.2](execution.md#42-evaluation-order).
A transient borrow produced by an earlier argument remains active through the
invocation and its enclosing full-expression, so a later overlapping mutation
is invalid. When the earlier transient borrow is exclusive, a later operand of
the same call may not read the borrowed owner either, even through an
ephemeral receiver access whose result carries no borrow, such as
`values.end()` or `values.size()`. The classic
`f(values.begin_mut(), values.end())` spelling is therefore a semantic
rejection pointing at the reading argument, with a note at the exclusive
argument and a hint that whole-container operations take the container
itself. A read that completes in an earlier operand does not conflict with a
later exclusive borrow, so the reversed order remains valid. A mutation that
completes in an earlier argument may be followed by a later borrow when no
other active loan conflicts. Known-disjoint origin places remain valid in
either order.

The call uses its receiver after the arguments, so an argument may not move the
receiver or part of it: `p.show(take(std::move(p)))` is rejected (`GTI-S2018`),
as are the operator, subscript and callable forms.

A plain overloaded subscript or dereference store over a local, parameter,
receiver, or existing loan uses one non-escaping two-phase mutable call-result
loan. Target evaluation reserves the exact stable place while leaving its
mutable parent active, so the right operand may create temporary read-only
children. The reservation itself cannot be used as a reference, stored,
returned, synchronized across, or exposed to raw memory. After every
overlapping right-operand child ends, one explicit activation suspends the
mutable parent and must be followed immediately by the committing assignment.
A right operand that completes to an owned value without borrowed state ends
its temporary reads before that activation, whether it loaded a scalar or
copied a class into a call: `values[i] = keep(values[i])` is accepted for a
copyable `Pixel`, while moving the element out still requires an explicit
whole-value move the language does not yet admit for indexed places.
Failure cleanup may end an unactivated reservation without ever publishing
write authority. Ordinary retained references, symbol-rooted globals, and
calls outside this compiler-generated store schedule do not gain two-phase
behavior.

For a nested target, the reservation includes its exact unretained mutable
call-result receiver ancestry. This lets `grid[i][j] = grid[k][l] + delta`
complete read-only RHS access without making the intermediate row exclusive
too soon. Each selected target accessor still runs once, target-first. The
terminal activation requires overlapping RHS loans to end, activates the
whole chain, and commits through the exact terminal referent. Normal and
failure cleanup retire children before their receiver ancestors. Retained,
escaping, stored-dependency and uncertain receiver loans are not converted
into reservations. In a dereference-store RHS, read-only operator access is
preferred under the same rule as subscript-store RHS access; an explicit
mutable-reference context is not downgraded.

The ordered ordinary-call and constructor schedules implement this rule:
`inspect(tree.append(node), tree.lookup(index))` may complete the append before
the lookup creates its loan, including when append reallocates owned storage.
Resolved free/generic helpers preserve the same origin and order. A borrowed
carrier passed by value retains its owner dependency; moving its shell into a
parameter does not shorten the owner's loan. The reverse order remains an
error, as do mutation under an already-live lexical loan, overlapping mutable
parameters, and a later read under an earlier exclusive loan. This does not
introduce last-use ending for full-expression temporaries or borrowed results.

Local reborrowing normally infers its relationships. It uses plain `T&` and
`mut T&` reference declarations:

```gti
mut Widget& parent = widget;
mut Widget& child = parent;
int& observed = child.value;

inspect(observed);
child.update();  // the read-only child ended after inspect
parent.reset();  // the mutable child ended after update
```

These local loan transitions do not by themselves authorize arbitrary stored
or escaping lifetime graphs. Reference fields and owner-dependent carrier
values use the bounded stored-reference contracts below; returning a local
child must satisfy the independently checked return-origin rule, not merely
the fact that it is a valid local reborrow. L-RANGE-02 separately defines
range-level and per-element reborrows: an exclusive parent covers the whole
traversal, its one mutable element child is confined to the current iteration,
and the parent fully reactivates only after that child ends.

For a supported local loan, the compiler can end it after its final
straight-line use, at a reachable `if` merge, or on a branch entry that does
not use any carrier. The planner recurses through nested `if` trees, so
invalidation inside a nested arm can receive an endpoint after that path's
final use while sibling paths end independently. A terminating arm leaves
through ordinary loan cleanup; every reachable fallthrough arm must still
agree at its merge. When a carrier predates an ordinary `while`, body-first
`do`/`while`, or classic `for`, any carrier use in that loop projects the
loan's last use to the loop exit. The loan stays active through zero or more
iterations, all backedges, and `continue`, then ends once after
condition-false and `break` paths converge. A loan created inside the body
remains per-iteration, and a loan first created by a `for` initializer ends
with the loop scope. A pre-existing loan may also end at a switch's unified
exit. When an invalidation is immediately followed by the matching `break` on
the same path, the compiler may end the loan after that path's final carrier
use and before the invalidation. MIR normalizes the other relevant outgoing
edges before they join, and its verifier requires their loan states to agree.
This is not general nested switch/loop flow, and unproven nesting remains
conservative. A nested block can always provide an explicit earlier lexical
end.

A receiver-, argument-, or global-tied call result that is consumed without
being stored ends its MIR loan at the enclosing full-expression boundary. This
includes a borrow used to compute an `if`, loop, or switch condition. Retaining
the result in a reference or borrowed-state value still uses the applicable
retained-loan rule above.

A plain assignment to a field projected from an element reached through a
mutable checked subscript confines the element's exclusive loan to the
commit. The right operand is evaluated first and its transient element loans
end before the checked access call that begins the write loan, so
`points[i].x = points[i].x + delta` on a container of class elements is valid
under
[Execution Section 4.2.1](execution.md#421-operands-calls-and-assignments)
and behaves like its cross-statement read-then-store form. A retained
overlapping borrow still rejects the write through the ordinary loan rules
above.

Nested checked unique-owner arrow chains such as `root->next->next` support
field access, replacement, and calls, retaining each intermediate borrow until
its dependent child ends. Empty intermediate owners retain checked failure
and ordinary cleanup, including an already staged replacement value.

A borrow reached through an owner stored inside a result follows the same
rules. `value()` returns a reference tied to its receiver, and an owning
handle's checked pointee is storage the receiver contains, so
`DirectPayload& payload = *opened.value();` may be retained in a local, or
returned from a function whose result borrows from a read-only
`expected<std::unique_ptr<DirectPayload>, E>& opened` parameter. Replacing,
moving or mutating the `expected` while that reference is live is rejected.
Ranges over `value()` and `error()` use the general range rules; see
[ranges over `expected` payloads](ranges.md#ranges-over-expected-payloads).

Reference globals, nested references, and references over fixed arrays or
compiler-private owner handles remain unavailable to ordinary source. A
free/static reference return is accepted only under the exact global/static
origin or one compatible reference-parameter rule: a read-only return selects
one read-only origin and a mutable return selects one mutable origin. A
non-escaping local reference may borrow the public `std::unique_ptr<T>` class
itself, but conservatively prevents transfer or mutation of that owner for the
rest of the function.

Stored-reference carriers support owner-tied values such as iterators, views,
and application service contexts. A class or struct may contain any number of
direct `T&` and `mut T&` fields, or nominal fields recursively containing such
references. Each reference-bearing field path retains its originating place
and permission. There is no shared/exclusive cardinality limit: independent
owners and proven disjoint fields may coexist. Overlapping shared dependencies
are permitted; an overlap involving an exclusive dependency is rejected.
Repeated shared origins retain distinct field identities rather than being
collapsed into one fabricated field. A direct reference must
bind from one exact reference parameter with the same access mode. A nested
carrier field initializes from one exact carrier parameter, or an explicit
tree of nominal constructor calls whose arguments terminate in exact enclosing
parameters. Each dependency keeps its original parameter, nested field path and
access mode even when constructors reorder arguments. Factories, default
arguments, argument packs and arbitrary expressions do not acquire a guessed
constructor-origin summary. An exclusive dependency uses explicit movement
when transporting an existing carrier. A carrier whose reference paths are
all shared supports whole-value copy or move assignment when its other fields
support that operation. This replaces the carrier value; it does not permit
reseating an individual reference field. An exact local replacement releases
the previous dependencies after their last use, while independent copies keep
their own dependencies. A live reference to the replaced carrier still prevents
the write. Stores through a container accessor conservatively retain the union
of its element dependencies. Carriers with exclusive reference paths remain
non-assignable. This revises the earlier blanket restriction on assignment of
reference-bearing carriers.

A plain struct can supply that constructor through
[designated construction](static-semantics.md). The generated constructor
takes a reference parameter for each direct reference field and binds the
field to that parameter. Omitting a sibling's value default leaves every
reference bound to the same caller place. For example, a designated
`mut int&` needs writable storage, and moving the resulting struct transfers
its exclusive borrow. A local used as a supplier cannot escape with the struct.

A read-only carrier permits copy construction when its ordinary fields are
copy-constructible, and move construction when they are movable. A copy
constructs a new carrier shell, copies its ordinary fields independently, and
adds aliases to the same shared owner dependencies. A carrier with any exclusive
path is move-constructible but not copy-constructible: its complete dependency
set is transferred, never duplicated. An instance method may return a carrier
whose dependency is derived from `this`; a free function or static method may return
one when compatible reference or carrier parameters supply its checked origin
set. Multi-origin returns must preserve all summarized parameter dependencies;
they cannot substitute local storage or select a different dependency set on
another return path. Passing an exact carrier by value with an explicit move
transfers its existing loans through an ordinary function just as through a
constructor. This does not exempt a live child reborrow or another overlapping
loan, and a reference parameter does not authorize such a transfer:

```gti
class Iterator<T> {
  T& current;

public:
  Iterator(T& value) : current(value) {}
  T& operator*() { return this.current; }
};

class WriteView {
  mut int& current;

public:
  WriteView(mut int& value) : current(value) {}
  mut int& get() mut { return this.current; }
};
```

That dependency set survives ordinary calls, concrete generic substitution,
explicit moves, checked returns, and lexical destruction. A helper may
therefore construct a cursor or view from one owner, pass the carrier through
a concrete move relay, and return it to the caller without losing the owner
loan. For a mutable carrier, construction suspends direct access to the exact
owner, a move transfers that suspension, and the final carrier end reactivates
the owner. A mutable method may create a call-local or retained child reborrow;
that child must end before the carrier dependency can end. Dependency
propagation follows the selected argument and is verified before backend
entry; it is not inferred from an emitted C++ reference field. See
[`041-owner-dependencies.gti`](../../examples/041-owner-dependencies.gti) for a
runnable shared factory/generic relay and an exclusive write view.

A single-path shared carrier may retain a read-only child of an exclusive
carrier or mutable reference. This downgrades access for that child, not for
the parent: the exclusive parent remains suspended until every shared copy of
the child has ended. Moving the parent or changing the original owner while
any such copy remains live is rejected. A mutable range traversing a borrowed
carrier additionally retains its receiver's physical lifetime and underlying
stored dependency; neither can end while the iterator remains live.

A carrier may be built straight from a reference that a call returns, without
binding that reference first. For `std::string_view& Box::get()`,
`box.get().begin()` is a text iterator over the returned view, as is
`maybe.value().begin()` for a `std::optional<std::string_view>`, and a
function `Cursor open(std::string_view& view)` may receive `box.get()`. An
unrelated user carrier follows the same rule: `attach(panel.current())` may
build a `Dial` that holds the `Gauge&` which `Panel::current()` returns. The
carrier stores a reference to the returned referent itself, so the call's
result stays borrowed until the carrier's last use, exactly as for
`std::string_view& view = box.get(); view.begin()`. The carrier also retains
the external owner of the text the returned view holds, if any; literal text
has none. Changing that owner, or the accessor's receiver, while the carrier
lives is rejected (`GTI-S2017`). A carrier class can also be constructed
directly from the returned reference, as in `Cursor(box.get())`; the
constructor retains the same referent and external owner dependencies as a
factory call that returns the carrier.

Nesting uses the same rule, rather than an exception for a particular library
type. For example, `std::pair<Iterator<int>, bool>` may carry one iterator and
an insertion flag, and another nominal wrapper may contain that pair. The
compiler tracks the complete field path to the reference; copying a shared
wrapper aliases its owner, while moving an exclusive wrapper transfers its
dependency. Extracting an exclusive nested field also requires a move. A
by-value carrier may return its exact externally borrowed reference field,
but cannot return a reference to its own shell or an ordinary owned field.
A read-only method may expose a shared reference through a mutable reference
field without granting the caller mutable access.

Constructors may compose these carriers directly as fresh arguments, such as
`bundle(Bundle(View(right), View(left)))`. Each result field retains the exact
external owner selected by its constructor, including reordered inputs and
shared/exclusive permissions; intermediate temporary shells do not become the
owners. A cleanup-owning fresh argument transfers its object and dependency
into the next constructor. If that construction fails, normal parameter and
subobject rollback still run exactly once before the external loans retire.
This does not permit copying an exclusive carrier, aliasing two exclusive
fields, or using an owner while a retained loan remains live. The bounded
constructor-origin proof follows ordinary constructor producers and their
prepared inputs; this change does not introduce a new escaping-call or
lifetime-annotation rule.

Composed shared carriers conservatively retain their complete dependency set
when a method exposes a reference or a subview. Such a projection does not yet
release an unrelated owner independently. `std::paired_span<L, R>` is an ordinary
source-defined client: it holds two spans, uses the shorter input length, and
offers indexed `first`, `second`, and `subspan` operations. It has no special
compiler recognition: its checked iterators and reference proxies use the same
general stored-dependency and range protocols as application-defined carriers.
Whole-carrier by-value forwarding is supported. A by-value borrowed carrier
may return one of its externally stored references under its declared lifetime
contract, including selection between multiple stored fields. A local reference
bound to such a field can return the same referent under that contract. The
carrier's own local storage cannot supply a returned reference. The result
retains every supplier permitted by the declaration, and receiver-based
accessors also preserve their complete published owner set.

An ordinary local, parameter, or returned reference may refer to one of these
borrowed-state objects. It protects two distinct things: the object's physical
storage and the external owners retained by its fields. For example, an
accessor returning a reference to a contained service keeps both that service
and the dependencies it borrows alive. Moving or replacing the service while
the reference remains live is rejected even if all external owners survive.
A function may return one reached through a reference parameter's stored
references, at any depth and through local reference aliases
(`X& pick(Y& y) { return y.x; }`, `X& deep(W& w) { return w.y.x; }`), as a
method returns one through `this`. The caller keeps the argument borrowed and,
through it, the object and every owner its stored references reach: replacing
the object or writing an owner while the result is live is GTI-S2017.
The same rule applies to unrelated user-defined wrappers and concrete generic
or lambda reference parameters; it does not recognize library names.
Constructors storing such a reference retain both dependencies too. Adapters
may be nested: borrowing an adapter retains every intermediate object's
lifetime as well as its external owners. Shared access at any layer cannot be
upgraded by a mutable outer adapter. Constructor failure releases these loans
only after rolling back already-initialized fields.

An observing enum pattern that borrows an ordinary owned payload (for example,
an error string beside a reference-valued success alternative) protects the
enum's physical storage. The enum's external dependency group is not its
parent authority. A reference to the enum itself remains the normal parent
when matching through that reference. The live payload borrow prevents moving
or replacing the enum; selecting a stored reference instead retains its exact
external owners under the separate checked selection rule.

A reference of a base or interface type to a borrowed carrier references the
carrier object exactly as a reference of the carrier's own type does: the base
type hides the stored references, not the object's lifetime. `Gauge& view =
direct;`, a call relaying such an argument and a function returning one each
keep `direct` borrowed while the view is used, so moving or replacing `direct`
then reports `GTI-S2017`, and doing so after the view's last use is valid.

Reference access and stored-field access are independent. A mutable reference
parameter stored in a constructed object's field or base transfers its
exclusive access when that initializer completes. The constructor can use the
parameter to evaluate the initializer, then must use the stored field to reach
the referent; reading or writing through the original parameter conflicts
with the stored borrow. A mutable reference
to a shared view can mutate its own eligible fields, but cannot turn a stored
read-only reference into a mutable one. A read-only reference to an exclusive
view cannot call its mutable methods. Copying a copyable shared view through a
reference creates a distinct object retaining the original external
dependencies, not a reference to the source object's shell. Such a copy may be
returned by value under the existing return-origin rules. Returning a reference
to a local copy or by-value parameter remains invalid; `GTI-S2017` or the
existing by-value-carrier `GTI-S2085` diagnoses the escaping storage.

Named lifetime contracts coexist with constructor parameter bindings and
unambiguous direct return expressions that establish field-wise origin maps.
A factory may reorder its parameters or bind several shared fields to one
parameter; unused parameters do not become result dependencies. Ordinary
local carriers may compose shared and exclusive references from independent
reference parameters, including through nested carrier constructors. Those
parameters provide the initial permissions, not competing loans; the resulting
carrier still excludes conflicting use of each referent until its own borrow
ends. A live overlapping child borrow is not exempted by this rule. Ordinary
accessors and operators preserve the selected stored field's permission and
origin rather than using the carrier's first dependency. Caller metadata is
checked against the callee's actual returned origins before backend entry.
A scalar reference result that can select between several external owners
retains every possible owner, even though the reference itself has no stored
field layout. Its local aliases preserve that full origin set. Conflicting
writes to either owner are rejected while the reference is live; ordinary
last-use analysis releases those protections after its final use.
See [`109-borrowed-aggregates.gti`](../../examples/109-borrowed-aggregates.gti)
for an application context borrowing four different service types and moving
through a generic relay, then composing the same dependencies through fresh
nested constructor arguments.

Local copies made inside a borrowed receiver/reference body currently require
the same complete carrier type as that entry; a differently typed nested field
copy still needs per-copy dependency-path representation. Direct supported
field access and reference-returning accessors do not require that copy.
A direct by-value accessor may return a nested copyable shared view using its
exact field-origin contract. Calling that accessor creates an independent
view retaining the external resource, rather than a reference to the enclosing
object's shell. It does not grant mutable access to the resource. An accessor
returning a reference to an owned field or owned storage still protects the
enclosing owner; an external resource remaining alive cannot make an element
reference survive destruction or movement of its own storage owner.
This also applies when a reference is returned through a local alias or an
identity wrapper. A borrowed operator may expose a fresh temporary's inline
storage for an immediate read within the full expression; that reference
cannot be retained in a local or returned from the function. An exact
stored-field result instead retains the external referent and does not borrow
the temporary carrier's inline storage.

A class may inherit a base that stores references. The base subobject's
stored references are the derived object's own: the base initializer's
constructor supplies them, each keeps the region its base declares (so
`Derived<a> : Base<a>` and `Leaf<a, b> : Root<b, a>` keep each field's own
origin), methods and callers read them as ordinary fields, and the base's
destructor runs while they are still borrowed. A reference read out of one
stored field of a composed local carrier depends only on that field's own
supplier.

Arrays of borrowed carriers,
global/static or captured borrowed storage, dependency-changing returns, and
assignment that would replace a carrier's dependency remain rejected. Mutable
dependencies are limited to an exact
stable local, parameter, receiver, or existing-loan origin. They do not admit
raw or opaque origins or unproved dynamic-index identity. Named lifetime
parameters describe these checked relationships; they do not supply missing
storage or access evidence for an escaping child reference.

An ordinary borrowed class may declare a destructor. A source destructor makes
that class noncopyable; use explicit movement to transfer its cleanup obligation.
A borrowed class whose source destructor or nested borrowed field/base can use
or release a dependency retains that dependency until cleanup finishes, not just
its last explicit read. Moving
it transfers the cleanup obligation and the same dependency protection. It may
be passed by value or moved into another direct field under the existing
constructor origin contract. Failed construction rolls back initialized fields
before releasing their dependencies. These rules do not grant mutable access
through a shared reference, permit reseating reference fields, or make a
resource thread-safe. Intermediate borrowed carrier shells and their external
owners must also outlive that cleanup. The destructor may write through a `mut`
reference its object holds, so a function cannot return a view made through that
reference, or store it for its caller, when the object is its own local or
by-value parameter (`GTI-S2017`).
Existing bounded structured last-use
rules still apply; a narrower scope can make the complete dependency endpoint
explicit. See [cleanup-bound guards](../../examples/118-cleanup-bound-guards.gti).

Generated cleanup of an unrelated owning field is not a dependency-release
operation. A record containing `int& value` and an owning error string may
relay `value` after consuming the record; destroying the string does not end
the external integer's lifetime. A source destructor, a declaration-bound
resource capability, or a nested cleanup-bound borrowed field/base still
retains its dependencies until destruction. A value can also hold a dependency
in storage it reaches through an array, an owning pointer or a raw pointer, as
a vector of views does. Unknown release shapes, and generic shapes that grow
each time they recur, are conservative; a type that only reaches itself again,
as a list node does, adds nothing. Semantics records this structural
distinction and MIR independently verifies it; it is not a special case for
result or view names.

The compiler-trusted mutex guard retains its separate direct exclusive-access
capability. Wrapping it in another carrier remains outside the supported
field-origin contract: its effective exclusive permission is stronger than its
declared shared resource field. General cleanup retention does not manufacture
or downgrade that synchronization authority.

Retaining one of these values creates a semantic owner loan, so the owner
cannot be moved, replaced, or used through a mutable method while that loan
remains live. Moving the carrier transfers the same loan identity; creating a
read-only alias, including copy construction of a shared carrier, adds a
carrier to that identity. Dropping one shared copy ends only that shell's
lifetime; owner protection remains until the final reachable use of every
alias. An exclusive carrier has only one transferable shell.
The same alias rule applies to a named local shared payload-enum copy when
the complete origin, access, field-path and alternative-tag set is unchanged.
It preserves every external owner, including additional owners, after the
original carrier's last use; it does not permit assignment or copying an
exclusive or cleanup-bound capability.
This does not remove child-loan ancestry: every returned dependency must
still reach its declared external owner, with or without an intervening copy.
Local references may relay incoming authority; a local object's storage or a
separate cleanup-bound carrier cannot provide an escaping dependency.
Direct reference alternatives can retain an eligible caller-owned reference
through a copied return under their verified result contract.
HIR carries
proven straight-line, nested-merge, and conditional branch-entry endpoints,
along with bounded switch-exit and same-path immediate-break endpoints. MIR
records every carrier on one loan and emits an explicit borrow ending only
after the frontend-selected aggregate endpoint, or after cleanup for a
cleanup-bound carrier. These are GTI lifetime rules;
the emitted C++ reference field is only a backend representation.

Vector, string and span iterators retain checked references to ordinary
source-defined owners through the same stored-reference contract available to
application classes. A mutable range iterator carries one exact writable owner
dependency from `begin_mut()` until range cleanup. Its shell is noncopyable:
duplicating it would duplicate an exclusive capability. No special permission
to reference a private prefix-storage type is needed. Applications still cannot
name compiler-private unique-owner or primitive text capabilities directly;
their separately checked lifecycle/representation contracts are unaffected.

Restricted member `operator*`, `operator->`, and `operator[]` declarations may
return these receiver-tied references. A wrapper can provide paired read-only
and mutable receiver overloads, selected from the use of the result as for any
accessor pair, while semantic analysis records the selected method and
returned access mode. `operator->` performs exactly one checked
reference step; recursive C++ proxy behavior is not exposed. `x->m` then names
member `m` of the place that reference designates, looked up on the referenced
type exactly as `.` looks it up on that place. The referent need not be a
class: a `std::string_view&` result supplies the view's builtin members, so
`label->size()`, `label->empty()` and `label->end()` and, for
`std::optional<std::string_view>`, `maybe->size()` work as `(*maybe).size()`
does. A scalar or `c_string` referent has no members, so member access through
it is a source error (`GTI-S2000`). A text-view iterator may be built
directly from the returned view, as `maybe->begin()` or `label->begin()`.
These checked nominal operators remain distinct from built-in raw-pointer
`*`, `->`, and `[]`, which require an unsafe block and create no borrow or
loan.

Range-based `for` uses `operator*` through the same receiver-tied rules. A
read-only declaration records a shared range loan and a loop-bounded read-only
element loan. A `mut T&` or `mut auto&` declaration records one exclusive range
loan plus one mutable child element loan per iteration. The child ends before
increment or every loop exit; while the parent remains active it rejects every
overlapping owner read, mutation, move, drop, or second traversal. A shared
value borrowed from one element [can be kept](ranges.md#keeping-a-view-of-an-element)
while the loop changes later ones. Both
self-contained iterators and confined owner-tied iterators are supported.
Fixed arrays use an indexed place rather than a pointer; an owned nominal
temporary is transferred into loop storage and destroyed once after all range
and element loans end, including failure cleanup. The compiler does not expose
a raw pointer or public intrinsic for iteration; see [`ranges.md`](ranges.md).
For exact `named_expected.value()` read-only sources, the shared range loan is
instead rooted in the complete named `expected` and begins only after the
checked extraction succeeds.

### Disjoint cursor elements

`[[unsafe_disjoint]]` on a class or struct asserts, for its use as the cursor of
a [mutable range loop](ranges.md#keeping-a-view-of-an-element), that:

- each `operator*() mut` after an `operator++()` returns an element that does
  not overlap, own or belong to any element returned earlier in the traversal;
- `operator++()`, the comparison and the cursor's destructor do not change
  elements already returned; and
- the elements live in the range's storage, not in the cursor.

The loop may then keep a shared borrow of an earlier element while it changes a
later one. It is an unsafe obligation of the cursor's author, like Rust's
`unsafe` mutable slice iterator: a false assertion can make safe callers
unsound. It grants nothing outside range loops, takes no arguments, may occur
only once, and applies to classes and structs, not interfaces (`GTI-S2059`).

### Destructors that do not read their contents

A source destructor may read anything the object holds, so a dependency stored
in the object must stay valid until that destructor finishes. A class whose
values hold a view of a string declared after them is rejected (`GTI-S2017`):
the string ends first.

`[[unsafe_drop_unobserved]]` on a class or struct asserts that its destructor
reads no borrowed value the object holds. It may destroy what it owns and
change bookkeeping, such as a count of live elements. The class is then treated
as if its cleanup were generated: it keeps a dependency until cleanup only
when a field or base it destroys does. A value kept in its storage that has a
destructor of its own is still checked through that destructor. Containers in
the standard library declare it, so a vector of views can be destroyed after
the text it viewed:

```gti
[[unsafe_drop_unobserved]] struct Slots<std::vector_element T> {
  mut std::vector<T> items;
  Slots() : items(std::vector<T>()) {}
  ~Slots() {}
};
```

It is an unsafe obligation of the class's author, like Rust's `#[may_dangle]`:
a destructor that does read a borrowed value it holds can then read freed text.
It takes no arguments, may occur only once, and applies to classes and structs,
not interfaces (`GTI-S2059`).

## Raw Pointers And Ownership

A raw pointer is a nullable, trivial, non-owning value. It does not keep the
pointee alive, destroy it, transfer an allocation, or create a semantic loan.
The compiler therefore cannot use a raw-pointer value to reject a later move or
destruction of the pointee. Establishing that the pointee remains live and
valid is an unsafe-code proof obligation.

Binding mutability and pointee access are separate. In `mut T*`, `mut` allows
the pointer binding to be reseated; `T` remains writable. In
`mut const T*`, the pointer may be reseated but the pointee is read-only.
Raw-pointer bindings and fields require explicit initialization so an absent
address is represented visibly with `nullptr`.

Safe code may form an inert address of an admitted checked place and carry,
compare, pass, return or copy compatible raw pointers. Raw projections beneath
address formation, dereference, indexing, member access, arithmetic, and calls
through pointer-bearing C declarations require `unsafe {}`. The address alone
extends no lifetime and creates no checked loan. This gate transfers
the validity, lifetime, alignment, initialization, bounds, provenance, aliasing,
and native-call obligations listed in
[`raw-pointers.md`](raw-pointers.md) to the programmer.

The intended ownership pattern is to keep a raw handle in a nominal class,
perform native operations inside small reviewed unsafe blocks, and use the
ordinary generated move and cleanup machinery to guarantee exactly-once
release. The class owns the resource; the raw pointer field still does not.

## Ownership Transfer

An ordinary constructor creates a fresh object; initializing a binding from
that construction does not require the type to permit movement of an existing
object. Explicitly deleted copy and move constructors still reject copying or
moving a live binding. This permits stable-identity values such as `once_flag`
to be constructed locally or in permitted global storage without making them
relocatable. Existing global cleanup and concurrency restrictions still apply.

`std::move(value)` is a compiler-defined explicit move operation with familiar
C++ spelling. It accepts a named movable local value, by-value parameter, or
writable field place rooted in one of those values or in a mutable `this`.
Checked field access through `operator->` is also supported. A directly owned
fixed-array element is movable when its index is an in-range compile-time
integer value and its containing local, parameter, or writable field has an
exact ownership place. Move-only values require `std::move` at consuming calls,
initializers, and assignments. One bounded return rule is implicit: `return
name;`, with optional grouping, consumes `name` when it is a whole local or
by-value parameter, its type exactly equals the function result type, and that
type is movable but not copyable. Copyable named returns remain copies.
Conversions, fields and other projections, globals, references, captures,
temporaries, and immovable values do not receive this rule. Copyable values may
still be moved explicitly so generic code does not need an ownership-specific
spelling.

A move consumes the source binding. Any later read is a semantic error, even
for a copyable type, rather than observing a C++-style unspecified moved-from
state. A `mut` binding becomes available again after a valid plain `=`
reinitialization. A moved field becomes available after valid plain assignment
to that exact field. Sibling fields remain usable, but the moved field and its
containing value cannot be read or transferred until reinitialization. A method
cannot return while a field of `this` remains moved on any reachable path.
Immutable bindings may be consumed but cannot be reinitialized. Branches merge
value and field state and report a later read when any reachable path consumed
the place; loops conservatively account for zero or more iterations.

Ordinary instance methods and value-producing arithmetic/bitwise operators
may declare a consuming receiver with trailing `&&`, as may `operator()` and
conversion operators (`operator Target() &&`).
This is a receiver capability, not a general `T&&` type. Free and static
functions have no receiver and cannot use this qualifier. Assignment,
compound assignment, and increment/decrement retain their mutable contracts;
comparisons and `operator bool` retain their read-only contracts. Dereference,
arrow, and subscript do not gain consuming forms. A conversion, whether
`Target(value)` or a declaration's implicit conversion, selects its receiver
exactly as a member call does: `std::string text = make_builder();` consumes the
temporary, `std::string text = std::move(builder);` the moved owner, and
`std::string text = builder;` is rejected rather than consuming `builder`.

A named value never selects a consuming member implicitly. An owned movable
temporary, including a returned intermediate or conditional result, or an
explicitly moved receiver prefers an otherwise-exact consuming overload.
Examples are `make_builder().append(part)`, `base / first / second`, and
`std::move(base).append(part)`. The first `/` on named `base` selects its
read-only overload; later owned intermediates may select consuming `/`.
If no consuming overload matches, ordinary receiver-qualified fallback remains
available. Other arguments keep their existing copy/explicit-move rules.
Receiver selection adds no implicit conversions or argument ranking.
The [consuming builder example](../../examples/088-consuming-builders.gti)
demonstrates preserving a named root while reusing owned path intermediates.

The receiver may
mutate or move from its fields because the whole exact receiver place is being
consumed, and it may finish with moved fields rather than restoring a value
that is no longer available. A reference or borrowed class/enum result must
have a complete checked supplier contract independent of storage owned by the
consumed receiver. Argument and global suppliers are permitted. A receiver
supplier must cross an exact stored reference along its typed field/base path;
neither the receiver shell nor its owned fields or owning pointees survive by
virtue of the result's lifetime annotation. Every return path is checked, so a
mixture of external and receiver-owned suppliers is rejected. A proven empty
carrier alternative may have no suppliers; a reference result may not.
Mutually exclusive control-flow paths may each consume
the callable, but any path permitting a second invocation or later use is
rejected by the same availability analysis as an ordinary explicit move.
Inside a consuming method, `std::move(this)` explicitly transfers the whole
receiver, for example in `return std::move(this);`. It requires the complete
receiver to be available, movable, and free of tracked borrowed state or a
conflicting live borrow. Subsequent use of `this`, its fields, or an implicit
instance-method call is rejected. Moving only a field does not authorize
transferring a partially moved whole receiver. Whole-receiver transfer is not
an implicit return rule.

Consuming methods and call operators may be virtual, pure, or interface requirements.
An override must preserve the exact consuming receiver capability along with
its parameter and result types; a read-only or mutable operator is not an
override of an `&&` requirement. A concrete owned receiver may invoke the
selected virtual member after an explicit move or on an owned temporary. This does not grant ownership
to an interface reference or to a borrowed pointer dereference.
An explicitly moved nominal receiver with active cleanup is materialized as a
caller-owned temporary. Invocation aliases that value; it does not transfer it
into a callee parameter. The temporary remains alive through later sibling
evaluation until the enclosing full expression ends. Failure before or during
invocation, or during a later sibling, drains the same active obligations in
reverse construction order. A consuming operator may move from a `mut` field;
the extracted value owns its cleanup and the receiver retains only its remaining
fields. Read-only and mutable fallback overloads selected for an explicit move
operate on this same materialized value.

Inside a consuming method, immediate invocation of an owned nominal
or stored-lambda field, `std::move(this.field)(arguments)`, or a named method
`std::move(this.field).method(arguments)`, instead operates in
place. Its
remaining resources stay in the outer receiver through that receiver's full
expression, including later arguments and failure cleanup. Grouping the moved
callee does not change this rule. The field becomes unavailable for subsequent
use; retaining its storage does not permit another invocation. The selected
call must return an owned value or void, not a reference or tracked borrow.
This rule covers writable, ordinary field-only paths rooted in consuming
`this`, not reference fields. It also permits immediate invocation through a
transparent mutable owning-storage accessor, as in
`std::move(*this.target)(arguments)`. The compiler must prove that the exact
nonvirtual, zero-argument accessor has one return of the checked private
unique-owner borrow or inline-polymorphic-storage mutable read of one direct
field. The owner wrapper is consuming `this` itself or a writable field-only
path beneath it. Its availability is consumed while its physical cleanup
stays with the outer receiver. Only the accessor's temporary result loan is
used for invocation; an unrelated live alias still conflicts. Ordinary
references, raw-pointer dereferences, local owners, and extraction of the
pointee do not gain an ownership-transfer capability from this rule.
`std::inline_polymorphic::invoke_once<R>` uses this proof to invoke an inline
payload, and the same unique-owner proof for its boxed fallback. Neither the
public owner type nor the method name is compiler-recognized. The inline
payload policy still requires inert cleanup and failure-free relocation;
consuming access does not grant eligibility to cleanup-bearing payloads.
Stored lambdas keep their exact closure identity and invocation policy;
fixed arguments and expanded argument packs use the same retained checkpoint.
Explicit extraction into a local remains an actual ownership transfer and
retains that local's ordinary cleanup scope.
The owned-inline-consumption named-method extension revises the earlier materialization rule for
an immediate moved field: its cleanup now follows the enclosing receiver's
reverse field order, as an immediate call operator already did. For example,
consuming `first` in an owner with fields `first, second` leaves destruction in
the order `second, first`. Extracting `first` into a separate local still
transfers its cleanup to that local.

A destructor does not acquire consuming-receiver permission. It may observe
or mutate its available fields, but cannot move a receiver field into a local
or invoke it through `std::move(this.field)`. Cleanup retains responsibility
for those fields. Moving a separate local owned value inside the destructor
remains an ordinary permitted ownership transfer.

An explicitly moved lambda with owned captures uses the same full-expression
lifetime. Its environment is moved before argument evaluation, invocation uses that
environment in place, and capture cleanup runs exactly once at the normal
or failure boundary. This also applies to an exact lambda moved into a generic
by-value parameter and invoked there: that callee's full expression owns the
receiver lifetime, not the caller's surrounding expression. Consuming the
environment does not make its captures mutable; only `mut` in the capture list
does (see [Changing And Moving Out Owned
Captures](#changing-and-moving-out-owned-captures)).

Source-defined `std::function<R(Args...) &&>` and
`std::move_only_function<R(Args...) &&>` use this rule for erased invocation.
The wrapper is invoked through an explicit move, and its remaining captures
survive until the caller's enclosing full expression ends, including later
sibling evaluation and failure cleanup. This does not permit consuming through
an arbitrary borrow. The owning wrapper profile is integrated; subsequent
inline/erasure breadth must retain the same ordered invocation and cleanup
contract rather than reopening the original L-CALL-02 implementation.

Fixed-array ownership state is tracked per constant element. Moving element
`i` leaves a different constant element `j` available, but makes the containing
array partially unavailable. Plain assignment to the same element restores it;
the whole array becomes available again only when every moved element is
restored. The same holds along any path of constant indices and fields, such
as `grid[1][0]`, `rows[1].name` or `owner.cells[1][0]`: siblings at every
level stay usable, and each containing element or record is partially
unavailable until the moved part is reassigned. Branch joins and loop
backedges preserve `available`, `moved`, or `maybe moved` state for each
tracked element. A dynamic index may select any element, so a path with a
dynamic index anywhere on it cannot be a move source, and it cannot read or
mutate through a possibly moved constant element. This is a safety fallback,
not a backend array limitation.

References are borrows and cannot be consumed. Globals require interprocedural
state and dynamic indexes lack an exact element identity, so those places
remain rejected as direct `std::move` sources. An
`[owned = std::move(source)]` capture initializer moves from the enclosing
scope while constructing the closure. The lambda's body may move the capture
out again, which makes the lambda callable once.
Fields reached through a borrowed reference are also rejected because the
owner state cannot be updated. Passing a temporary to `std::move` is rejected
because the temporary is already a value.
Direct self-move assignment such as `value = std::move(value)` is rejected
rather than inheriting backend-specific self-move behavior.

### Exact Generic Callable Transport

A free function's direct immutable by-value generic parameter may carry one
exact lexical lambda across either of these bounded ownership destinations:

```gti
T relay<T>(T value) {
  return value;
}

class callable_owner<T> {
  T value;

public:
  callable_owner(T value) : value(std::move(value)) {}
};

callable_owner<T> own<T>(T value) {
  return callable_owner<T>(std::move(value));
}
```

The caller must still pass a named lambda with `std::move`. The first form uses
the exact-return rule to consume the noncopyable concrete parameter and
preserves the exact concrete lambda as the declared generic result. A copyable
instantiation keeps ordinary copy-return behavior. The second form
constructs a concrete generic owner whose sole field has that exact substituted
type and whose constructor moves its matching parameter into the field. The
closure's move-only captures and cleanup obligation move with it; the source is
unavailable and the final owner cleans the environment exactly once.

This is not lambda-result inference or type erasure. A transported lambda must
be movable. Checked borrowed captures retain their dependency places and access
through concrete generic transport and field storage, as described below;
unreviewed raw pointer captures remain unavailable. A class's effective
`unsafe_transfer` assertion is an
explicit unsafe boundary for its internal raw representation, including when
that class is nested inside another owned capture. Its author must guarantee
that movement preserves the represented ownership and pointer validity through
final cleanup; this is not inferred from a destructor or a library name.
A false conditional assertion, `unsafe_share` alone, or a tracked borrowed
field cannot provide that permission. Direct raw-pointer captures remain
rejected. This revises the original blanket recursive raw-field rejection so
source-defined owning types retain the same transport as private owners.
`[[unsafe_owned]]` on a class or struct separately asserts that its raw
implementation state has no external lifetime dependency and remains valid
through movement and final cleanup. It grants neither transfer nor sharing,
and cannot hide checked references, views, or borrowed captures. This is an
unsafe obligation of the implementation author, not a compiler proof inferred
from a destructor. An invalid assertion can make safe callers unsound.
Every concrete generic type argument must independently pass the same ownership
check without inheriting the enclosing assertion; this conservative rule also
applies to phantom arguments. Nested instantiations are checked by concrete type,
not merely declaration identity. The assertion does not require a hidden payload
to be movable or thread-capable. It takes no arguments, may occur only once,
and applies to classes and structs, not interfaces or functions.
Examples 177 and 179 demonstrate unrelated reviewed state and local callbacks
holding observers of thread-affine payloads. This attribute adds no runtime
state: existing exact callable movement and cleanup remain authoritative in MIR.

Example 55 demonstrates a source-defined string capture; unrelated reviewed
owners have the same rule. The examples above describe the original
exact-transport minimum, not a restriction to one-field owners: ordinary direct by-value generic
parameters, concrete field storage, final value packs, and explicit interface
erasure also support source-defined owning callback wrappers. Each concrete
body must retain its exact callable identity, ownership, and cleanup schedule.
Returning fresh closures by inference, implicit ownership copies, and namespace/static
closure storage remain outside this contract. Checked borrowing and signature
erasure are separate general facilities, not implicit owning transport.

A raw pointer transports an address, not the closure object it may name. It
holds no capture and invokes nothing, so passing `holder<Callable>*` to a
generic helper creates no callable argument boundary, and a raw pointer
member of a type argument does not either. General object-lifetime helpers
such as `std::construct_at`, `std::assume_ref`, `std::destroy_at` and
`std::layout_of` therefore accept closure-bearing objects. Reaching the object
again keeps its explicit unsafe obligation, and the checked reference that
`assume_ref`/`assume_mut` return borrows a closure-free owner witness. A
reference to a closure-bearing object is still a callable boundary. Direct
`F&`/`mut F&` parameters now admit visible, proven confined invocation and
forwarding, using ordinary checked loans and retaining caller ownership.
An otherwise unclassified `int peek<T>(T& value) { return 1; }` still rejects
a lambda argument with GTI-S2046 because it establishes no callable contract.
An exact checked-reference relay may instead preserve the parameter's borrow
without invoking or owning the callable. Its checked return-origin contract,
not a public helper name, establishes that boundary.
[`136-inline-closure-cells.gti`](../../examples/136-inline-closure-cells.gti)
keeps a closure in an application-defined inline cell this way.

The semantic model records which immutable bindings are explicitly moved. The
C++ backend must not equate those bindings with physical C++ `const`, while HIR
represents the operation directly as `Move` rather than an ordinary function
call. These are backend contracts for a source-level rule, not C++ semantics.

The nominal wrapper may be used as a local binding, parameter, return value,
class field, fixed-array element, or non-escaping local reference. A class or
array containing it becomes move-only through structural field traits. Unique
owners remain unavailable as globals. Fixed generic functions, methods,
classes, and constructors may use move-only type arguments because typed HIR
rechecks each concrete body after substitution. Copies remain errors; calls
and initializations still require `std::move` for named move-only values,
while exact whole locals and by-value parameters may move implicitly on
return. Typed HIR also retains concrete variadic
pack elements. A pack containing any move-only element is consumed as one unit
by its first `values...` expansion, so forwarding it again is a use-after-move
error. Copyable packs may still be forwarded repeatedly; individual pack
elements cannot yet be named or moved separately.
Exact generated copy/move construction through a generic helper such as
`T construct<T, Args...>(Args... args) { return T(args...); }` follows the same
rule: a single move-only `T` is moved from its pack once, while a copyable `T`
is copied and may be constructed again from that pack. This is ordinary
generated transfer, not a user-defined move constructor or forwarding-reference
facility.
Mutable-reference elements likewise permit repeated exact forwarding: each
element retains an exclusive entry capability over its caller-owned referent,
not ownership of that referent. Ordinary call-site exclusivity rules reject
overlapping mutable/mutable and mutable/read-only inputs before the pack is
formed. Forwarding does not make the immutable grouped binding reseatable.

### Capture Initializers

A capture may be given a value by any expression:

```gti
auto call = [next = count + 1, name = this.name.clone(), owned = std::move(buffer), made = make()]() -> int {
  return next + int(name.size()) + owned.read() + made.read();
};
```

The initializer belongs to the enclosing scope: it sees that scope's names and
not the other captures of its own list. It runs once, when the closure is made,
left to right with the rest of the list. The capture's type is the type that
`auto name = initializer;` would give a local, and the same rules say what the
initializer may be: an ordinary place is copied, a move-only one needs
`std::move` (`GTI-S2003`), and a fresh value is moved into the closure, which
drops it with its other captures. If a later initializer leaves, through a
failure or `?`, the captures already made are dropped, latest first.

A value that borrows keeps its loan in the closure, exactly as a captured local
of that type does. A later initializer in the same list may not conflict with a
borrow an earlier capture took (`GTI-S2017`), as for the arguments of one call.
Text that an expression borrows from a local owner needs a name first
(`GTI-S2045`): write `std::string_view view = owner.view();` and capture `view`.

### Changing And Moving Out Owned Captures

A lambda's owned captures, `[name]` and `[name = expression]`, are read-only
in its body unless the capture list marks them `mut`:

```gti
int total = 10;
mut auto add = [mut total](int amount) -> int {
  total += amount;
  return total;
};
add(1);  // 11
add(1);  // 12; the enclosing `total` is still 10
```

`mut` works the same way with an initializer, `[mut items = std::move(items)]`.
The change is kept between calls, so a lambda with a `mut` capture needs mutable
access to be called: a `mut` binding or parameter, or
`std::function<R(Args...) mut>`. A lambda called where it is written, or
through `std::move`, belongs to the calling expression and needs no binding.
Copying such a lambda copies its captures, and each copy then changes its own.

The body may also move an owned capture out. The whole capture needs no `mut`;
moving one field of it does:

```gti
auto deliver = [message = std::move(message)]() -> std::string {
  return std::move(message);
};
std::string text = std::move(deliver)();
```

A lambda that moves a capture out can be called only once, so calling it
consumes it: call it as `std::move(deliver)()` or where it is written. Calling
it any other way is an error (GTI-S2046), including in a generic function that
might call its parameter again. This holds even when the body moves the
capture on only one path, or assigns it a new value afterwards. Captures the
body did not move out are destroyed as usual after the call.

Two kinds of capture stay as they were. A `mut` owned capture cannot have a
type that may hold a reference or a text view (GTI-S2027), since the body
could then store something in it that does not outlive the lambda. And a
capture that already holds a checked reference cannot be moved out
(GTI-S2018).

In a generic function, a lambda has the same calling rules in every instance.
A lambda whose body moves a capture out only inside an `if constexpr` branch
that the generic check did not select is rejected (GTI-S2018).

### Borrowing Captures And Callable Views

A fresh lambda may be supplied directly to a typed macro expression parameter.
The macro determines when each occurrence constructs its closure and evaluates
its capture initializers. An unused argument or an untaken branch constructs
nothing and creates no runtime move, loan or cleanup. All written lambda bodies
and capture types are still checked. Repeated uses construct separate closures
of the same written lambda type; moving one named owner into two such closures
is rejected by ordinary ownership analysis. A named callable retains its usual
copy/move and invocation rules.

An explicit `[&value]` capture takes a shared/read-only borrow of a named,
addressable local or parameter. `[mut &value]` takes an exclusive mutable
borrow and requires a mutable binding and mutable invocation of the closure:

```gti
mut int count = 0;
mut auto increment = [mut &count](int amount) -> void { count += amount; };
increment(2);
```

These are checked references, not raw pointer captures. Each environment field
retains its origin place, access mode and parent loan. Multiple captures and
disjoint fields use the same place-overlap rules as ordinary references.
Inside the lambda body a by-reference capture behaves as a reference
parameter: using it while an overlapping reference taken from it is still
live is rejected, while references to disjoint fields stay independent. A
capture list borrows a named local, parameter, or the current method receiver,
not a capture of an enclosing lambda. Copy
and move captures retain any checked dependencies already present in the
captured value; a lambda's text over a captured view that does not hold
ownerless text borrows what the closure captured and cannot be returned from
the function (see [Text a lambda captured](#text-a-lambda-captured)). Shared environments can
be copied when all their other fields can; an exclusive borrowed capture makes
the environment noncopyable. Moving the environment transfers its dependencies
without moving their referents. Borrowed environments cannot be assigned or
relocated as independent objects.

A generic function that takes ownership of a closure with borrowed captures
can return the exact closure with its result borrow tied to that parameter.
Passing a fresh borrowing lambda to a factory that returns it inside a
different class is currently rejected (GTI-S2046). A named closure can be
transferred with `std::move` when the factory has a checked contract that
moves the closure into an exact result field.

Within an instance method, `[&this]` borrows the receiver read-only and
`[mut &this]` borrows it exclusively. The latter requires a mutable receiver
and a mutable closure binding. Access captured members explicitly through
`this.member`; `this` denotes the checked receiver object, not a raw pointer.
For example:

```gti
int read_with_callback() {
  auto callback = [&this]() -> int { return this.value; };
  return callback();
}
void increment_with_callback() mut {
  mut auto callback = [mut &this]() -> void { this.value += 1; };
  callback();
}
```

The capture borrows the whole receiver. While it is live, ordinary receiver
access must respect that loan, including access outside the closure. Copying a
shared closure preserves the borrow; an exclusive closure cannot be copied.
Neither capture transfers ownership or extends the receiver's lifetime. The
same escape checks apply when passing or storing these closures as for named
reference captures. `[this]` is rejected: there is no implicit pointer copy or
receiver ownership capture. Static methods and free functions have no receiver
to capture. Nested capture of an enclosing closure's receiver capture follows
the existing rejection of reference captures of enclosing captures.

The restrictions last through the last proven use, or through cleanup when
the stored type's destructor needs the dependency. An ordinary nested block
can be the final-use endpoint after its cleanup. Loop backedges and later uses
keep the dependency live.

Owner decision (2026-10-27): a closure environment follows the same structural
rule as a class. It is an aggregate of its captures with no source destructor:
its generated cleanup destroys the owned captures and never uses a borrowing
capture. Moving an owner with a destructor into a closure therefore does not
extend its borrowing captures to the closure's destruction.
`[cell = std::move(kept), &base]` borrows `base` only through the closure's last
use, exactly as a class holding `int& base` beside an owned field does. A
closure stays a cleanup-bound carrier only when a capture is itself
cleanup-bound, such as a moved-in guard whose destructor reads its reference;
that dependency then lasts until the closure is destroyed. Before this decision
every closure that held borrowed state and needed cleanup was treated as
cleanup-bound. Concrete generic parameters and user-defined fields
can store these environments, but cannot let them escape their owners. The
owning `std::function` family does not acquire permission to erase borrowed
state, nor can a borrowed environment cross a managed-thread boundary.

Reentrancy follows exclusive access rather than a special callback flag. An
invocation borrowing a mutable environment conflicts with another live mutable
access to the same environment or captured origin, including another argument
of that invocation. Shared/read-only calls may overlap when all dependencies
are shared. Native callback retention and thread-confinement obligations are
unchanged; a scoped callback is not an automatically safe native registration.

`std.functional` provides source-defined, non-owning
`std::function_ref<R(Args...)>` and `std::function_ref<R(Args...) mut>`.
Construct a view from a named callable of the exact signature. A read view
borrows it read-only; a mutable view borrows it exclusively and requires a
mutable view binding for invocation. Neither construction allocates or copies
the callable. There is no empty/null/default view. The callable and everything
it borrows must remain valid for all uses of the view.

A signature whose result is a reference carries a result-origin contract
inferred like a free function's: exactly one reference parameter of the
result's own access owns the result (a read-only reference for `R&`, a mutable
one for `mut R&`), and a reference to an erased object is never an origin (a
typed referent is reached through it only by exact restoration). The callable a
view or invocation pointer is built from must publish the same origin, and each
invocation's result borrows the argument at that position, never the view:

```gti
int& head(std::vector<int>& values) { return values[0u]; }
std::function_ptr<int&(std::vector<int>&)> first{head};
int& front = first(values);   // borrows `values`, not the pointer

auto middle = [](mut std::vector<int>& values) -> mut int& { return values[1u]; };
std::function_ref<mut int&(mut std::vector<int>&)> pick{middle};
pick(values) = 4;             // exclusively borrows `values` for the statement
```

Under RFC 0004 signature contracts, a signature whose eligible read-only
reference parameters share the result's region, as in
`for<lifetime r> int&<r>(int&<r>, int&<r>, bool)`, borrows all of them: each
invocation keeps every such argument borrowed, and the target the pointer is
built from may borrow any subset of them. (Signature types erase regions, so
two eligible parameters always form this union.) Without signature contracts
two eligible parameters are ambiguous. A mutable reference result names one
exclusive owner, so a signature with no mutable reference parameter or several
is always rejected (`GTI-S2093`), as are a read-only result over a mutable
parameter and a borrowed-state class result.

The owning `std::move_only_function` has the same reference-result forms,
`R&(Args...)` and `mut R&(Args...)`, each also with the `mut` receiver. Its
result's region is one that the invocation binds and that only the arguments
supply, so the result outlives the wrapper but not the argument. A signature
type names no regions: `R&` needs exactly one reference parameter, read-only,
and `mut R&` exactly one mutable reference parameter. Constructing or replacing
the target of any other signature is `GTI-S2079`. A target whose result comes
from a capture, its own storage, static storage or another argument is rejected
where the wrapper is constructed.

An invocation pointer cannot express that one argument retains a borrow
from another. GTI rejects a conversion that would hide such a store
(`GTI-S2045`). When the target's effects are unknown, the compiler must
rule out retention through its mutable arguments. An `unsafe` operation
elsewhere in a lambda does not exempt the lambda from this check.
A `std::function_ref` whose target, a lambda or a callable object, stores a
borrowing argument through a mutable reference argument is rejected where
the target is invoked (`GTI-S2017`). That includes moving a container whose
elements borrow into another argument, or swapping two such containers. The
thunk forwards its arguments as one pack, and a store through any of the
pack's reference lanes counts as a store into the caller's storage.

A signature whose result is `std::string_view` or `c_string` names no origin,
so an invocation through the pointer or view returns ownerless text and keeps
no argument's owner borrowed. Owner decision (2026-10-27): invocation pointers
are ownerless-only for text. Forming one, as `std::function_ptr` construction
does, from a namespace function whose text result depends on a parameter
reports `GTI-S2045` where the pointer is formed, related to that parameter. A
target that returns a literal-backed view or other ownerless text is accepted.
A lambda never relays a parameter's text, and the view a callable class's
`std::function_ref` invokes through a captureless thunk follows the same rule:

```gti
std::string_view same(std::string_view s) { return s; }
std::string_view tag(std::string_view s) { return s.empty() ? "empty" : "full"; }
std::function_ptr<std::string_view(std::string_view)> bad{same};  // GTI-S2045
std::function_ptr<std::string_view(std::string_view)> good{tag};  // ownerless
```

Carrying the signature's one text parameter as an origin, as reference
results do, was the alternative not taken; a direct call of `same` still keeps
its argument's owner borrowed.

#### Lambda Reference Results

A lambda may return a checked reference only with `-> T&` or `-> mut T&`.
With an omitted result annotation, reading a borrowed place returns a value.
A move-only referent cannot be copied or implicitly moved through that place.
Exactly one eligible parameter supplies the inferred result origin, and every
`return` must derive from that parameter. A mutable result requires mutable
input authority. A read-only result may borrow a read-only parameter or
reborrow a mutable parameter with reduced access. Two eligible parameters are
ambiguous; the return body does not silently choose between them. Inside a
class matched by a callable pattern `R&<result>(Args...)`, a lambda written
`-> R&<result>` whose final parameter is the pattern's `Args...` pack is
supplied by that pack's reference lanes alone, exactly as a method of the
class is, so `[](F& target, Args... values) -> R&<result>` names `values`.

This extends the earlier read-only lambda result contract. Local reference
aliases, nested reborrows and field projections may preserve the selected
parameter's caller-owned referent. Local objects, by-value copies, temporaries
and captures cannot supply an escaping reference. An alias cannot upgrade
read-only access. A result remains attached to the caller's owner until its
last use, preventing conflicting reads or writes according to its access.

Direct invocation and generic `F`/`F&` relays preserve that origin and access:

```gti
auto same = [](int& value) -> int& { return value; };
int& view = same(cell);              // borrows `cell`

int&<a> relay<F, lifetime a>(F& callback, int&<a> value) {
  return callback(value);
}

auto increment = [](mut int& value) -> mut int& {
  value += 1;
  return value;
};
auto increment_and_read = [](mut int& value) -> int& {
  value += 1;
  return value;
};
auto relay_alias = [](mut int& value) -> mut int& {
  mut int& alias = value;
  return alias;
};
```

The `mut` after `->` qualifies a checked-reference result; it cannot qualify
an ordinary value or raw pointer. A captureless lambda does not require a
mutable closure binding merely because it modifies an explicit argument.
These contracts require no runtime borrow bookkeeping or heap allocation.

Signature-erased `std::function_ref`, `std::function_ptr` and
`std::move_only_function` carry a read-only result derived from a read-only
signature parameter or a mutable one derived from a mutable parameter. The
read-only-from-mutable form applies to direct invocation only; unsupported
erased conversions are diagnosed before code generation. Named functions retain
their existing inference and explicit result-region rules.

A generic body may use a callable's reference result in any expression when a
requirement states it. The requirement's region names the argument the result
borrows, so the body is checked against that argument at its definition and
again in each instance:

```gti
concept finds<F, T, U> = requires(F& find, mut T&<a> state) {
  { find(state) } -> mut U&<a>;
};
void reset<F>(F find, mut Page& page) requires finds<F, Page, Counter> {
  find(page).n = 0;
  mut Counter& counter = find(page);  // exclusively borrows `page`
  counter.n += 1;
}
```

The requirement is exact, including its access: a read-only result over a
mutable argument (`{ find(state) } -> U&<a>` with `mut T&<a> state`) proves
nothing in a generic body, and neither does a mutable argument the body can
only read. The callable may be a parameter, a local, a field or a closure
capture.

A generic callable invoked where its body requires a copyable value without
borrowed state, as in `int observe<F>(F& callback) { return callback(0); }`,
also accepts a callable whose result is a checked reference to exactly that
type, such as `int&<static> fixed(int)` or
`int&<a> identity<lifetime a>(int&<a>)`. The selected signature's result
region (fresh per invocation, an elided input region, or `static`) governs
the reference, and the caller reads one value through it within the
invocation's full-expression; no borrow outlives the call. Binding that
result to a reference inside the generic body requires the result relationship
to be stated, by a requirement as above or by the body's own result region.

A generic relay names the parameter its result borrows with a result region; each concrete instance
verifies that the selected callable's own origin reaches exactly that
parameter. On a declaration whose result type is a generic parameter,
the result region binds only the instances whose result is a
checked reference and may name a final parameter pack, in which case the one
reference element of the expanded pack in that instance owns the result.
`std::function_ref` and `std::function_ptr` declare their call operators this
way.

A return type obtained from an associated type may itself be a reference.
With an explicit, verified result-region contract, that exact reference type
does not require appending a second `&` to the projection spelling. The same
instance checks prove its origin and access; generic locals and parameters
retain their existing explicit reference-declarator rules.

The named parameter may also be a by-value carrier with exactly one stored
checked dependency. In that case the result must relay that external owner:
returning the carrier's own fields, a different parameter's owner, or a local
is rejected. Consuming or destroying the carrier does not destroy its external
owner. This same declaration-relative contract is available to protocol
operations; it is not special treatment of any standard-library wrapper.

For a reference-bearing payload enum, the named parameter may carry several
checked external dependencies. Its complete contract preserves every active
field path, alternative guard and access mode. Selecting one reference may
leave several possible external origins at the call site; all remain protected
until that scalar reference's endpoint. A consuming match retires the old
carrier group only after the exact selected references acquire their successor
authority. This does not authorize a reference to the consumed shell or an
ordinary owned payload, nor does it infer a lambda lifetime contract beyond
the lambda rules above.

Two general facilities support this ordinary source wrapper:

- `std::erase_ref(object)` and `std::erase_mut(object)` return checked
  `std::erased_object&` and `mut std::erased_object&` respectively. Erasure
  preserves lifetime/access dependencies. The referent cannot be constructed,
  read as a value, or used to acquire transfer/share capability.
  Generic erasure protects the object's physical storage even when its type
  hides nested borrowed fields. Erasing a local carrier does not make its
  storage live as long as the carrier's external owners. A factory returning
  that erased borrow retains the same storage requirement, including when it
  returns a record containing the reference. The trusted operation
  uses the same input/result lifetime application as ordinary checked calls;
  it does not give ordinary unrelated types an opaque-view conversion.
  Read-only `std::erase_ref` also works during constant evaluation for
  supported values, with the same dependency on the original object.
- `std::restore_ref<T>(erased)` and `std::restore_mut<T>(erased)` require
  `unsafe`: the caller must supply precisely the original type. Shared erasure
  cannot be restored with mutable access. Restoration retains checked lifetime
  dependencies; `unsafe` does not make them disappear.
  During constant evaluation, `std::restore_ref<T>` checks the original
  referent type before yielding the same read-only borrow.
  For an inferred output region `a`, restoration requires `outlives<T, a>`
  independently of the opaque reference's storage lifetime. A generic helper
  with only an erased input declares that requirement explicitly; a typed
  `T&<a>` input already supplies it. An erased reference to static storage
  cannot turn a shorter reference stored inside `T` into a static reference.
  When the restored object itself contains borrows, those field dependencies
  remain conservatively bounded by the erased reference's checked witness.
  Ordinary helper functions can forward that restoration contract when every
  return is proven to restore the same opaque input. A matching signature
  alone does not grant restoration authority.
  A named restored-reference local may be returned only while retaining the
  exact selected reference-parameter witness and access permission, without
  another local-owned or cleanup-bound dependency. Ordinary local reborrows
  may relay that same witness under the general ancestry rule above; they
  cannot return a local object's storage or change its access permission.
- `std::function_ptr<R(Args...)>` is a non-null, typed GTI invocation pointer
  constructed from an exact namespace-function item or captureless lambda.
  It preserves GTI's failure and argument/result ownership convention. It is
  not a C ABI pointer and cannot turn unsafe, receiver-dependent or
  caller-context-dependent functions into ordinary safe targets. In this
  slice an invocation pointer accepts arguments of any value type, including
  owning class values, and returns scalar, reference, view and `void`
  results; an owning class value returned through the pointer is not yet
  representable in the backend and is rejected before native compilation.

The reference projection and invocation pointer capabilities are bound to
trusted declarations; no public wrapper spelling has compiler meaning.
Captureless thunks may expand a surrounding generic parameter pack. Their
concrete signature and each forwarded reference/value are checked normally.
[`156-borrowing-callbacks.gti`](../../examples/156-borrowing-callbacks.gti)
demonstrates direct view construction and unrelated user-defined callback
storage.

### Stateless Namespace Function Items

A selected namespace free-function item owns no capture
environment, storage address, or native resource. Its nominal identity and
exact signature are compile-time state, so it is trivially copyable, movable,
destructible, transfer-capable, and share-capable. An unambiguous eligible name
can initialize a local, pass through generic values and fields, be copy-captured,
and be returned with its exact type. Copies are independent zero-state values;
explicit moves still obey the ordinary moved-binding rules. Signature reference
types describe invocation arguments, not stored borrowed state. The existing
managed-thread boundary retains its once-task contract. None of this exposes a
native address or allows an unsafe function to become a safe callable.
A fresh function item may bind a generic `T&` parameter for one call, as in
`duplicate(identity)` with `T duplicate<T>(T& value)`, without a body-proven
confined contract when the call's result borrows nothing; MIR checks that the
temporary outlives each use. A borrowing result still requires one.

Contextual function names can also fill individual positions in a generic
parameter pack, including after a fixed parameter or another pack element.
Each name retains its own exact nominal identity. An unconstrained pack still
requires one eligible unambiguous function; its position does not provide an
overload preference or permit an unsafe function to become safe.

### Shared Ownership

`std::shared_ptr<T>` uses explicit `clone()` to add a strong owner of the same
object and compiler-controlled movement to transfer one handle. It is not
implicitly copyable and does not require custom copy/move constructor bodies.
Default/null construction produces an empty handle. Reset, null assignment,
move assignment, and swap change a mutable handle, not the shared object.
Dereference and member access return read-only borrows, even from a mutable
handle. Such a borrow protects the specific handle that supplied it; resetting
a different alias is allowed because the borrowed handle still owns the
object. `use_count()` is an observational snapshot, not exclusive-access proof.

`std::make_shared<T>(args...)` constructs a `storage_element` at its final
address using the general raw-region allocation and typed lifetime operations.
The object and its control block occupy one correctly aligned allocation.
The source factory places two independently constructed complete objects in
one region, aligning the payload after the control block. Separate source
guards and the allocation lease own constructor rollback. Allocation failure raises the
aborting `allocation_failure` report in `private_storage`; no pointee,
argument, local or managed-worker cleanup runs before process abort.
Successful publication transfers exactly one strong credit. Last-owner release
executes the exact payload type's verified cleanup through a stored function
pointer, with an implicit weak-credit guard preserving control-block lifetime during
payload cleanup, including defined failure.
Empty dereference/member access raises `empty_owner_access` in `member_access`.

The handle, control block, overflow-checked retain loop, final-release decision,
view conversion and allocation policy are ordinary GTI source. Retain uses
relaxed compare/exchange; release uses wrapping release decrement after establishing a live strong
credit, followed by an acquire load only on the final release. General compiler facilities still supply
object layout/lifetime, borrow checking, capability predicates, function-pointer
calls, atomic target instructions and defined failure. Public shared ownership
no longer uses the private `shared_owner` capability.
The initial source implementation used a 24-byte handle, a cost accepted on
2026-10-28. LLVM now represents its inactive cleanup state with the already
nullable control pointer under the general null-guarded-destructor proof. On the
supported 64-bit native targets the handle occupies 16 bytes, including array
stride. The factory still uses one allocation instead of the legacy two. These
are implementation properties, not a frozen public layout on every target.


This source implementation requires the LLVM backend because wrapping atomic
operations are LLVM-only. C++ compilation reports `GTI-B0003`; this is an explicit
support regression accepted with the source replacement. Scalar atomics are
available in both execution profiles without a host thread-runtime requirement;
thread creation and waiting retain their separate restrictions.

`shared_ptr<Derived>::upcast<Base>()` and the equivalent
`std::upcast_shared<Base, Derived>(owner)` explicitly consume one derived-typed
handle and return a base-typed handle. The target must be a public polymorphic
base. Existing aliases retain their original static type, all handles retain
one control block and one strong count, and the conversion itself neither
allocates nor introduces a failure edge. This is the ownership mechanism for
heterogeneous shared interfaces such as logger sink collections; a public
`sink_ptr`-style name is an alias or spelling of `shared_ptr<sink>`, not a
second reference-counted pointer type. Ordinary calls do not perform this
conversion implicitly.

#### Checked shared downcasts

`base.downcast<Derived>()` borrows a shared handle to a polymorphic public
base. The requested type must be a storage element publicly derived from
that base. There is no implicit conversion. A null source or an allocation
of any other type returns an empty handle without changing either count.
An intermediate base does not match an allocation of a further derived type.

```gti
auto slot = std::upcast_shared<Slot, Counter>(std::make_shared<Counter>(1));
auto counter = slot.downcast<Counter>();
if (counter != nullptr) { std::println(counter->read()); }
```

Success retains exactly one strong credit on the original block. The
caller can release either handle first. A reference through the result
still borrows that handle. This adds no mutable access, allocation or
change to destruction. An upgraded weak base handle uses the same check.
Normal transfer and sharing requirements continue to apply.

Aliases of the same type match. Private declarations in distinct modules,
different generic type or value arguments and different access modes remain
distinct. A concrete lambda type can be an argument of the requested
type. Its identity includes the lexical lambda, expansion path, enclosing
type and value arguments, signature and capture types. Changing the
captured values alone preserves the type. Separate lambda expressions
remain distinct even with identical bodies. A function item, an unresolved
signature or a missing source identity still causes static rejection.
The identity is internal to a build and cannot be supplied by the caller.
It contains no lifetimes. So every lifetime of the requested type must be
`static`, as the upcast asked, and a generic function that downcasts to its type
parameter `D` needs `requires outlives<D, static>`. A type argument with a
callable that takes or returns a borrow, such as
`Handler<std::function_ptr<void(std::string_view)>>`, has no identity and is
rejected; a class of its own with that callable as a field has one. A
closure that captures such a callable keeps its identity. With
`GTI_NATIVE_BORROW_CHECK=1` that callable has to be for `static` or for any
lifetime, and a value has to show it: an empty `Tag<F>()` or the computed
`std::meta::field_type<Held<F>, 0>` does not. Without that setting a downcast can
confuse a closure that captured a callable for `static` text with one for any
text ([#1762](https://github.com/lang-gti-official/gti/issues/1762)).

Shared handles can cross threads only when `T` is both transfer-capable and
share-capable: another thread can perform the last release. Atomic reference
counts do not make the pointee's ordinary mutable methods safe. Synchronized
read-receiver APIs such as `atomic<T>` retain their own checked permission.
A mutex derives both transfer and sharing from its payload's transfer
capability: the lock serializes payload access, and the payload may ultimately
be destroyed on another thread. Consequently a shared mutex owner can cross
threads when its payload transfers. A lock guard remains non-transferable;
neither allocation nor shared reference counting overrides thread affinity.

`std::weak_ptr<T>` is a move-only observer, constructed from a strong handle
or returned by `shared_ptr::downgrade()`. `clone()` adds a weak credit;
reset, null assignment, generated move assignment, and swap manipulate the
observer. Empty and expired observers report zero `use_count()` and true
`expired()`. These queries are snapshots, not a guarantee that promotion will
succeed. `lock()` returns an empty strong handle after expiry; otherwise it
atomically acquires a strong credit and returns a read-only shared handle.
There is no weak dereference operation. Borrows come from the promoted strong
handle and protect that handle in the ordinary way.

The control block has strong and weak atomic counts. Weak includes one implicit
credit for the entire live strong population. Last strong release destroys the
payload exactly once, then drops that implicit credit even when cleanup raises
a defined failure. Last weak release destroys the control block and frees the
original allocation. An expired observer can therefore be cloned, moved,
queried and destroyed without accessing the retired payload. Promotion uses
acquire compare/exchange on a positive strong count and never revives zero.
Both strong and weak increments reject count overflow before modifying the
count; credit-backed releases use wrapping release subtraction followed by a final-
release acquire load of the same counter. After publication all modifications
are read-modify-writes, and zero is never resurrected. Atomic write-read
coherence makes the final acquire observe its preceding zero write; that write
belongs to the release sequence of every earlier release. Thus destruction
observes writes preceding all releases, including payload cleanup before the
implicit weak release. The acquire remains a synchronization effect even though
its numeric result is discarded.

Weak handles have the same conditional thread permissions as strong handles:
`T` must support both transfer and sharing, because promotion can create a last
strong owner on the receiving thread. A weak observer created from an already
upcast strong handle preserves its adjusted view. There is no implicit view
conversion and no conversion that inspects an expired payload.

Weak observation can break ownership cycles, but strong cycles are not collected.
An expired observer retains the combined allocation, including the former
payload's storage, until the final weak credit is released. The current source
weak handle, like the source strong handle, occupies 16 bytes on supported
64-bit native targets under the same general null-state proof; this remains
an implementation detail, not a frozen ABI.

### Shared Mutation On One Thread

`std::ref_cell<T>` in `std.ref_cell` owns one value that shared owners can
change. It checks the borrow rules while the program runs, in every execution
profile:

```gti
auto favorites = std::make_shared<std::ref_cell<Favorites>>(Favorites());
auto other = favorites.clone();
favorites->borrow_mut()->add(42);
int n = other->borrow()->size();
```

| Operation | Receiver | Result |
| --- | --- | --- |
| `borrow()` | read-only | a `ref_cell_guard<T>`; fails while a write guard is live |
| `borrow_mut()` | read-only | a `ref_cell_mut_guard<T>`; fails while any guard is live |
| `try_borrow()`, `try_borrow_mut()` | read-only | the same guard, or an empty one on a conflict |
| `replace(value)`, `take()`, `swap(other)` | read-only | exchange whole values under write borrows |
| `get_mut()` | `mut` | `mut T&` without a run-time check |
| `into_inner()` | consumed | the value |

A refused borrow is a `GTI-R0017` panic that reports the caller's location and
which kind of borrow was live. An empty guard converts to `false`, and using
it raises `empty_owner_access`.

Guards are move-only. A guard borrows its cell, and through it the handle that
supplied the cell; a reference obtained from a guard borrows the guard. All of
these are ordinary checked borrows. Destroying the guard ends its borrow, on
every exit including a defined failure. A guard that is a temporary lasts until
the end of its full expression, so `cell.borrow_mut()->add(cell.borrow()->size())`
is a conflict. There is no poisoning: after a failure unwinds a write guard,
the cell can be borrowed again and holds whatever the failing code left.

A cell never becomes shared between threads: it is not share-capable, so a
`std::shared_ptr` to one is neither share- nor transfer-capable, and no
program-wide cell exists under the concurrent profile. The cell itself is
transfer-capable when `T` is. Guards are neither. Use `std::mutex<T>` for
state that several threads change.

`T` must be movable and contain no checked borrow, so a cell cannot be used to
keep a short borrow in a longer-lived value. Storing borrowed text or an object
that holds references through a guard is therefore rejected (`GTI-S2045`), as is
constructing a cell from a container that holds them. Store a copy, such as a
`std::string`; text that lives for the whole program, such as a literal, is
allowed. This applies to any guard: a class with a destructor, a reference
member and a raw-pointer member. The value lives in its own
allocation, which is the one that raw-pointer writes change; the cell's fields
stay constant, and read-only references keep their ordinary meaning.

Two strong owners that reach each other through cells are never destroyed.
This leak is defined behaviour, as with any `std::shared_ptr` cycle: make the
back reference a `std::weak_ptr<std::ref_cell<T>>`.

## Nullability And Allocation Failure

Owning pointers may be empty, including after movement. Boolean and `nullptr`
comparisons inspect that state. Dereference and member access on an empty owner
produce a defined GTI runtime failure rather than undefined behavior.
For `std::unique_ptr`, both read-only and mutable access now follow explicit
MIR failure edges: initialized live values are cleaned before status 70 and
`GTI-R0008` are reported. The original trusted `std.memory` operation owns
the source site and `dereference` or `member_access` detail. A failed checked
destination also cleans a completed, unpublished right-hand value.

An owner may be initialized directly from the exact `nullptr_t` literal and
may be reset or assigned `nullptr` later:

```gti
mut std::unique_ptr<Entity> entity = nullptr;
entity.reset();
entity = nullptr;
```

Initialization selects the source-defined
`std::unique_ptr<T>(nullptr_t)` constructor. Assignment selects the
source-defined exact `operator=(nullptr_t)` overload. `reset()` and null
assignment destroy a present pointee exactly once and leave the owner empty;
repeating either operation on an empty owner is valid. The owner remains
move-only and its ordinary scope cleanup remains deterministic.
An explicit field constructor initializer such as `Node() : child(nullptr) {}`
uses the same target-typed construction rule as `child = nullptr` on the field
declaration. It does not turn an ordinary call's `nullptr` argument into an
implicit owner conversion.

This is not a general implicit class conversion. In particular, an ordinary
call such as `consume(nullptr)` does not construct a `unique_ptr` argument;
call arguments still require an exact parameter type.

GTI implements the Rust-style allocation-failure model adopted by
[ADR 022](../decisions/022-safe-typed-allocation.md#revision-rust-allocation-failure-model-2026-10-09).
Exhaustion in an infallible process allocation such as `make_unique`,
`make_shared` or infallible vector growth produces a best-effort,
allocation-free `GTI-R0011` report and aborts the entire process at the detector.
It performs no cleanup, stream flushing, observer invocation or worker-to-join
handoff. Allocation exhaustion during existing failure cleanup also aborts;
it is not a contained secondary `GTI-R0014` failure. The optimizer may remove
unobserved process allocation/release pairs under the recorded allocation
non-observability contract; calls to application resources retain their
observable policy/effects.

Recoverable allocation remains an explicit `try_` operation's `expected`
result. Typed storage and custom resource factories supply such operations;
`try_make_unique` and `try_make_shared` remain separate completion work.
Native allocator exceptions do not escape into source.

Class/struct allocation with a selected ordinary constructor separates byte
allocation from object construction. The owner is published only on success.
Exhaustion aborts without cleaning prepared arguments. Once construction begins,
its parameters belong to the constructor: an ordinary **constructor failure**
is contained, frees unconstructed storage, never publishes an owner, and
preserves the constructor's original failure record. This includes the currently proved
constructor rollback family, including generated-cleanup owning fields such
as strings. Completed fields are cleaned before earlier-created constructor
parameters, in reverse field order; an enclosing source destructor remains
inactive if construction fails. The selected zero-argument owning-base family
also propagates base-constructor failure before the derived body runs. A
completed base is cleaned after later derived construction fails. A generated
field/base/pointee aggregate ending in lifecycle-guarded leaf destructors
now preserves the original failure if a leaf destructor also fails, reporting
`GTI-R0014` with both sites. Empty owners perform no pointee cleanup. This
includes multiple resource owners and scalar/string ownership in the same
generated aggregate: cleanup runs in reverse field order, and a first failure
drains the remaining fields before propagation. A second failure stops cleanup
immediately. Destruction of vector/prefix storage and sparse storage now
applies this protocol in reverse live-element order, including source-leaf
class elements, unique owners, nested collections, and generated aggregates.
An empty or moved-from collection performs no element cleanup. The allocation
is released after all live elements have been drained. Explicit vector
`pop_back()`, sparse-storage `destroy()`, and their source-defined `clear()`
loops use the same contained element cleanup. A failed removal retires that
element exactly once and propagates its original failure through caller
cleanup; a later destructor failure reports both records and stops cleanup.
Vector `erase(index)` also uses contained cleanup for these element families.
Successful removal shifts survivors into the hole through generated moves and
keeps the collection reusable. If the selected destructor fails, later elements
are drained in reverse order before caller cleanup handles the earlier prefix.
A second failure stops that sequence immediately, preserving both records.
An invalid index leaves the collection unchanged until caller cleanup.
Source-destructor classes with represented owning fields now use this same
protocol: their body runs while the fields are live, followed by reverse field
cleanup. A first body failure still drains fields; a failure during an existing
failure stops immediately and retains both records. This composes through direct
and unique-owned values, nested fields, and vector/storage cleanup and removal.
Partial construction runs only completed fields, never the enclosing source
destructor. Recursive ownership types, including `forward_list` nodes and a
source-destructor class owning another instance of itself, use finite MIR
cleanup recipes. Empty owners end the traversal; live children retain the same
first/secondary failure rules. This does not permit cyclic exclusive ownership
values or promise constant stack usage for arbitrary recursive destruction.
`forward_list` continues to detach and release nodes iteratively in its source
implementation. Other unrepresented element/payload families still need their
contained failure protocols.

`unique_ptr::reset()` detaches the old owner into a local source-defined owner
and leaves the receiver empty before that local is destroyed. Its cleanup uses
the same MIR failure protocol as scope destruction. Plain assignment over a
represented owning value now holds the replacement while explicitly cleaning
the old contents. Only successful cleanup commits the replacement. A first
cleanup failure drains the old value's remaining subobjects, then ordinary
caller cleanup destroys the uncommitted replacement and remaining locals. A
second failure terminates with both records. This covers represented direct
objects and unique owners, including moved and fresh replacements and checked
owner-field access and built-in fixed-array elements. Array replacement checks
every destination dimension before starting the old value's cleanup. Invalid
bounds leave the array unchanged and destroy the staged replacement through
ordinary caller cleanup. This includes fresh and explicitly moved values,
direct source-destructor objects, and arrays of unique owners. Unrepresented
cleanup families remain separate completion work.

Argument-bearing base construction, derived owning fields and source cleanup
have represented direct-construction schedules; generated base defaults and
selected unique-allocation rollback have their own focused tests. Do not infer
all allocation/constructor compositions from either one matrix. Generated
default/copy/move construction is also represented for admitted allocation
families. There is no terminal compatibility-body fallback: any further
profile needs exact selected construction, publication and rollback in verified
MIR before the backend may emit it.

## Destruction

Successfully initialized owned bindings are destroyed at the end of their
lexical scope in reverse successful-initialization order. Parameters are
initialized left to right and destroyed right to left after body locals.
Arrays destroy live elements in decreasing index order. A live class or struct
runs its cleanup body, destroys fields in reverse field declaration order, and
then destroys its state-bearing base. Closure captures are destroyed in reverse
capture-initialization order. An owned move capture transfers the source's
active cleanup obligation into its environment field; moving the closure
reparents that environment obligation and cleanup runs exactly once.

Temporaries and transient loans use the full-expression obligation stack in
[Execution Section 4.2.3](execution.md#423-full-expressions-and-cleanup). An
obligation that remains in the expression is discharged in reverse start
order; ownership transferred into a destination is reparented to that
destination instead. A partially initialized array, object, closure, call
frame, or result cleans only successfully initialized children, also in reverse
obligation order. The enclosing cleanup body does not run before the enclosing
lifetime begins. Movement transfers active resource/cleanup state while the
moved-from source retains any structural destruction required by its fields.

Every class and struct now has explicit frontend lifecycle metadata. Declared
constructors form exact-match overload sets. The compiler independently derives
default construction, copy/move construction, copy/move assignment, and
destruction from field traits; adding an ordinary constructor does not suppress
movement as it can in C++.

The exact declarations `Type() = default;` and `~Type() = default;` make the
compiler-derived default construction and destruction policy explicit. They do
not create empty source bodies: declaration initializers, checked default
construction of omitted nominal fields, state-bearing base
construction, reverse field/base destruction, and nested cleanup remain the
same as when the declarations are omitted. A defaulted destructor therefore
does not make a type noncopyable or require an active-drop flag.

A class or struct may explicitly default or delete copy and move construction:

```gti
Value(Value& other) = default;
Value(Value&& other) = delete;
```

These are public policy declarations, not ordinary overloads. `T&` is the
read-only copy source and `T&&` is confined to the exact move policy; general
rvalue and forwarding references are not introduced. Defaulting preserves the
structural result and is rejected when a base, field, stored reference, or
cleanup policy makes the operation unavailable. Deleting construction updates
the type's frontend traits, including concrete generic instances and enclosing
aggregates. Copy and move assignment remain independently derived.

A class or struct may instead declare one public `~Type()` cleanup body. The
body has an implicitly mutable receiver, is non-throwing, cannot return, and is
invoked automatically before fields are destroyed in reverse declaration
order. It is not a callable method. Declaring cleanup makes the type
noncopyable because the compiler cannot prove that duplicating copyable field
representations also duplicates the external cleanup obligation safely.

Cleanup-owning types remain movable when their fields are movable. Movement
transfers an active-drop state: moved-from values still destroy their fields but
skip the source cleanup body. Move assignment first runs cleanup for the active
target, then replaces its fields and transfers active state. This avoids C++'s
rule-of-five and moved-from destructor traps while preserving explicit GTI
transfer semantics. Custom copy and move constructor bodies remain unsupported.
Movement is a compiler-controlled ownership transfer, not a user-code hook.
Use explicit `clone()` methods for user-defined duplication and consuming
methods or factories for custom transformations. The custom-copy experiment
was withdrawn from the active campaign for further design consideration;
neither form of custom constructor body is required by shared ownership.

A type requires active cleanup when its own declared cleanup runs or a base,
field, or fixed-array element owns a resource/active cleanup obligation. A
namespace global or static field of such a type is never destroyed.
An owning `thread_local` object is: each successful per-thread
initialization registers its exact cleanup, run on that thread in reverse
successful-initialization order. A checked reference or borrowed-state value
cannot itself be retained in thread-local storage through thread shutdown.
Program-wide initialization and initializer-temporary cleanup use the
deterministic cross-unit order in Execution Section 4.2.4.

A closed payload enum also requires active cleanup when any alternative owns
an active-cleanup class. The enum carries one obligation whose concrete drop
dispatches only to the active alternative. Construction and whole-enum movement
transfer that obligation exactly once; tag-only matching borrows the enum for
the duration of the switch and does not move its payload. Move assignment
replaces and drops the destination's old alternative before transferring the
source obligation. In the bounded callable slice, the same obligation may move
through ordered argument staging into an ordinary callable's lexical parameter
slot and from its return into a caller-owned result slot. The result obligation
is inactive until successful publication, so failure cleans parameters without
dropping an uninitialized result. An ordinary non-polymorphic
class or struct may also own the enum directly in a field. Construction
rollback arms that field only after successful publication, generated movement
transfers its obligation with the containing value, and replacement of a
mutable field drops the old active alternative before accepting the new one.
Concrete generic class payloads and finite recursive owning-class containment
retain this same contract. MIR records active-variant/field cleanup selectors
and finite recursion through concrete class cleanup; a failing destructor does
not skip remaining sibling cleanup. Borrowed payload patterns introduce
arm-scoped shared (`auto&`) or exclusive (`mut auto&`) loans into stable enum
storage. Distinct fields of the selected alternative may be borrowed together,
including mutable bindings before or after shared siblings. Every such borrow
prevents replacement or movement of the whole enum while it remains live.
A checked return derived from the receiver or a reference parameter retains its
original owner dependency. A switch over
a consumed enum, a prvalue or an explicit `std::move`, instead owns the enum
until the selected arm's entry: by-value bindings take its fields by move and
release the drained enum without a second drop, while any other arm drops it
before its first statement.
Concrete generic callable instances and owning wrappers retain the same
obligations, including enum elements in storage-backed collections and inline
optional storage. No ownership rule follows merely from a generic argument's
spelling. Finite nested enum payloads and fixed arrays of supported payload
elements retain these construction and cleanup obligations. Passive native
records and unions may be payloads when their C ABI layout is validated.
Polymorphic enum callable transport, direct owning-enum lambda capture, arrays
whose elements are directly owning enums, payloads that are themselves
stored-reference class owners, unsupported
compiler-private payloads, native-layout owners containing owning enum fields,
and polymorphic bases remain diagnosed rather than inventing indirect cleanup
state.

Reference-bearing payload enums retain a complete dependency set rather than
one unconditional owner: each entry records an external origin, access mode,
field path and active-alternative guards. Nested enum values preserve those
paths during construction, calls, movement and return. A reference-free
alternative has a known empty set; it must not borrow an unrelated argument
just because another alternative needs one. This also applies after generic
reference substitution and when multiple other alternatives contain borrows:
the selected typed alternative, not the type-wide number of reference paths,
determines whether initialization needs external owners. Source-bodied empty
factories establish that complete fact through their return expressions; a bare
declaration or missing dependency metadata does not establish an empty proof.
A shared-reference enum may be copied when its other fields permit copying. An exclusive-reference field makes
the complete enum move-only, including when nested in another enum.

A named local class with unconditional checked-reference fields retains its
initializer's complete field-to-owner map when every stored reference path and
access mode is known. Moving that local into an enum payload preserves the
same external owners as constructing the payload directly from the call.
Whole-value assignment replaces the map; mutable calls on the object and
uncertain control flow invalidate it. Writing one field, or giving a call
`mut` access to it, keeps the map only when the field cannot hold a borrow. A
store of literal text into a text field also keeps it. A partial map or local
owner cannot prove a caller-owned return.

An enum payload cannot hold an object whose borrows were stored separately.
Assigning a text view that has an owner into a class that also stores a
reference creates such an object, and moving or copying it into a payload is
`GTI-S2045`, even while both owners are alive. The object itself stays usable
outside the enum.

A source class can retain that conditional dependency set in a field. The
current structural slice requires every retained dependency and alternative
guard to share one exact field prefix; selecting the field removes that prefix
from the whole set, never just the convenient subset. That field holds the
payload enum itself: a field whose type is another conditionally borrowed
class, such as a `Holder` storing an `expected<int&, E>`, is not yet supported
(`GTI-S2045`), and neither is an enum payload whose type is such a class
(`GTI-S2067`); classes with unconditional reference fields remain valid
payloads. A reference selected from a conditional carrier is
relayed only from a named local, parameter or temporary carrier, not through a
field, element or dereference of another value (`GTI-S2045`). Inside a loop, a
selection from a carrier declared before the loop requires a carrier the loop
cannot write: a local or parameter declared without `mut`, including a
read-only reference parameter. A writable carrier's dependency set is not yet
carried across iterations (`GTI-S2067`), so a `mut auto&` selection, which
needs mutable enum storage like any mutable payload borrow, is made before
the loop. A free function
whose carrier result could borrow from more than one eligible parameter is
ambiguous unless a result region names the owner, as for a plain
reference return. Empty-body constructors
establish the result from their exact field initializers, including a proved
reference-free alternative. The initializer may construct the enum in place or
move or copy a by-value enum parameter into the field, as in
`Shelf(Slot slot) : slot(std::move(slot))`; the object then keeps that
argument's external owners. As for a nested unconditional carrier, copying the
carrier out of a reference parameter, as in `Shelf(Slot& slot) : slot(slot)`,
is rejected (`GTI-S2045`) at that argument: the field and the caller's object
would share one guarded group, which constructor publication does not yet
represent. Take the carrier by value instead. A function may likewise return a
by-value carrier parameter whole, moved or copied, as in `Slot relay(Slot slot)
{ return std::move(slot); }`, and the result keeps the argument's owners. A
missing proof is not an empty alternative.
Implicit copying remains conditional on all fields being copyable; copying a
shared-reference wrapper retains the same external owners, while moving a
wrapper does not move those owners. A consuming method may return a selected
external reference after retiring the wrapper, but cannot return a reference
to the wrapper's own storage.

An implicit constructor uses the same complete dependency proof in variable
initialization and return conversion. The original expression remains the
constructor input; the constructed result carries a distinct checked set.
A fresh wrapper can also be consumed immediately, and an ordinary reference
return can relay the extracted external reference. The temporary's mutable
shell loan retains its producer's complete stored group through invocation;
retiring that shell does not retire the caller's referent. Consuming a fresh or
explicitly moved wrapper does not upgrade its dependencies either: a read-only
dependency stays read-only, so another wrapper may keep reading the same owner
while one is consumed. A relay must still
obey its own parameter-origin/access contract and cannot escape a local owner
or permit mutation while a returned shared reference remains live.

A reference accessor on a statically known reference-free alternative can
still be called when its checked body has no normal result for that
alternative. The compiler preserves the call's failure or nontermination;
it does not invent a referent or reject the call merely because no owner can
be supplied. This is an input-specific fact, not a `noreturn` property of the
accessor: calls on reference-bearing alternatives retain their ordinary
checked result. Unknown dependency information is insufficient to establish
this fact. Reference initialization, nested call arguments and reference
returns stop at the terminal call without publishing a reference.

An open generic receiver may not yet have a complete conditional inventory.
Only its dependent enum switch is deferred to concrete instance analysis;
every requested instance must establish the exact inventory and recheck the
selection, return and lifetime rules. Unrelated nondependent errors remain
diagnosed at the declaration. This is not permission to infer an external
owner from an incomplete type.

Selecting a direct reference field proves the active tag and retains all of
that field's possible external owners. Consuming the enum retires its old
dependency group before activating the selected references; moving the enum
does not move their referents. A returned selection publishes a separate return
capability and retires the local selection at the same boundary. MIR verifies
the executable selection, origin set, access and retirement, rather than
accepting matching return annotations as proof. Source-defined propagation can
therefore consume a borrowed-success/owned-error enum and forward the selected
success reference while preserving ordinary residual cleanup. A `has_value`
predicate alone grants no permission to project an unchecked alternative.

Construction and transport of nested reference-bearing enums do not yet permit
consuming an outer alternative into a new reference-bearing *value* pattern
binding. That nested value handoff remains a diagnosed structural goal, separate
from selecting a direct reference field; it needs its own transfer/retirement
proof. Neither this boundary nor the source-defined propagation protocol is a
special rule for a standard-library type.

Program-wide storage is never destroyed
([program end](execution.md#the-end-of-a-program)). `GTI-S2061` refuses
a type that needs cleanup for `constexpr` program storage, which is constant
data and cannot own anything, and names the declared cleanup, base or field that
causes it.

The C++ backend emits generated operations explicitly as `= default`,
`= delete`, or an active-state move implementation. Its hidden active flag is a
representation of the GTI drop rule, not part of object layout or a stable ABI.

Field immutability is enforced by GTI semantic analysis rather than physical
C++ `const`. This permits assignment to replace a mutable whole-object binding
without making its immutable fields individually writable in GTI source.

The semantic model marks types that require lexical destruction. Typed HIR
assigns stable values, bindings, callable instances, and class instances. MIR
now makes moves, projected places, loans, borrow ends, lexical drop points, and
control-flow cleanup explicit. Object layout facts and ordinary source cleanup
bodies are implemented; arbitrary user-defined copy/move bodies remain
unsupported. Neither lifecycle eligibility nor cleanup follows from the C++
backend's type traits.

## Structural Relocation

### Restoring initialized places

`std::exchange(place, replacement)` replaces one initialized writable place
and returns its previous value, retaining that value's ownership. Both values
must have the exact same structurally relocatable type. Prepare conversions
explicitly; a named move-only replacement requires `std::move`.

`std::swap(left, right)` exchanges two disjoint initialized writable places
of the same structurally relocatable type. The ordinary exclusive-reference
contract applies: self-aliasing, overlapping places, and conflicting live loans
are rejected. Neither operation requires copying or move assignment.

For now, neither operation accepts a polymorphic class that another class in
the program derives from, directly or through a generic class whose base
names it (owner decision, 2026-10-28). A reference of such a type may name the
base part of a derived object, and relocating a whole object there would
replace the dispatch state of the object around it. The exchange is rejected
with `GTI-S2018` at the call, whatever its operands, including two complete
locals. A polymorphic class nothing derives from, every non-polymorphic class,
and the checked indexed swaps below are unaffected. The language may later
relax this rule once complete-object provenance shows an operand is a whole
object.

Argument evaluation and replacement construction finish before transfer begins.
Failure there leaves the destination unchanged. The sealed transfer itself
uses generated, failure-free relocation: it neither calls user movement code
nor destroys the old resource. Every place is restored before any caller code
or cleanup can run. The returned old value follows ordinary exactly-once
cleanup, including the existing double-failure contract if its cleanup panics.
This does not permit arbitrary consumption through a reference or indexed place.

These operations do not introduce a mutable reference escape. Their exclusive
loans end at the ordinary call/full-expression boundary; an owning exchange
result carries the old cleanup obligation, not a reference to its former slot.
The current single-owner text-borrow model does not support exchanging dynamic
view dependency graphs through mutable references; these operations do not
erase that boundary. Such a call receives a semantic diagnostic, not a backend
failure. Create a new local view with an explicit owner instead.

Checked indexed swap takes one exclusive owner loan instead of two element
loans. It validates both initialized indices before transfer, accepts equal
valid indices as a no-op, and restores the complete initialized prefix before
returning. No user operation can observe an empty element. A live element
reference, iterator or other owner-dependent borrow prevents the mutation,
including the equal-index case. Array/vector `swap_elements`, array `swap`,
and vector sorting/reversal use this protocol; they do not permit arbitrary
movement out of an indexed element. A comparison that fails runs only between
complete transfers, preserving a valid permutation for deterministic cleanup.

### Relocation into empty storage

Relocation transfers one complete value into **empty, non-overlapping typed
storage**, ending the source value's lifetime. It neither copies the ownership
obligation nor replaces an already-live destination. Generated movement
transfers resource handles and active cleanup state; the source cleanup body
does not run, and the destination retains the one remaining cleanup obligation.
Ordinary assignments still clean up their old destination. Relocation does not
change `std::move`, implicit return movement, or move/use-after-move checking.

`std::relocatable<T>` describes structural eligibility without requiring move
assignment. The compiler derives it through generated movement, concrete
bases, fields, fixed arrays, payload alternatives, and owned captures. Deleted
movement and stored borrows deny it. Abstract classes and pointer-only native
pointee declarations cannot relocate as values. The bounded host-state policy
also excludes private thread, atomic, and lock-token state; having a native
move operation is not itself a relocation proof. A mutex relocates exactly
when its payload does: relocation constructs a fresh native mutex in the
destination, transfers the payload, and retires the source's native identity,
so no native mutex state moves. A held mutex is borrowed by its lock token and
cannot be relocated. Owning allocation
handles relocate independently of their pointee's movability. No class
annotation or unsafe opt-in is needed.

`std::bitwise_relocatable<T>` refines this to passive scalar state, fixed arrays
of eligible elements, and classes whose fields are all bitwise-eligible and
which have no bases, polymorphism, or declared cleanup. A closure is an
aggregate of its captures with no self-reference, base or source destructor:
it is bitwise relocatable exactly when every capture is, structural when some
capture is only structural (an owning string, say), and unavailable when a
capture is borrowed or cannot relocate. A class holding such a closure follows
the ordinary field rule. Deleted copy construction alone does not deny it:
relocation is not copying. Cleanup-owning
classes and tagged/optional carriers use generated structural transfer, not
bytewise copying. These concepts are constraints, not boolean expressions.

The bitwise concept is a language eligibility fact, not a promise about emitted
instructions or an unsafe `memcpy` API. The C++20/C++23 backend additionally
checks its representation's trivial copy, move-construction, and destruction
properties before using bulk byte transfer. Other representations retain
equivalent generated elementwise movement. In particular, a resource owner's
nontrivial C++ representation is never copied as bytes.

The first explicit public operation is
`std::storage<T>::relocate_to(mut storage<T>& destination, size_t count)` in
`std.memory`. It checks both capacities and every source/destination slot in
`[0, count)` before transferring anything. Source slots must be initialized;
destination slots must be empty. The source prefix becomes uninitialized and
can be constructed again; neither allocation is released. A zero count is a
no-op, including for zero-capacity storage. Existing storage element
requirements still apply. State/capacity violations remain defined
`invalid_storage_state` failures, not recoverable allocation errors.

Both owners are borrowed exclusively for this call. Self-aliasing and live
loans into either allocation are rejected by ordinary borrow checking, even
when `count` is zero. There is no address escape, overlap/memmove API,
replacement authorization, user relocation hook, or pinned/self-referential
object facility in this slice. Unsafe code retaining a raw address must still
obey its existing lifetime contract.

Vector/string growth uses source-defined initialized-prefix policy over the
same structural relocation eligibility. Sparse source loops invoke general `relocate_at`. Passive
eligible elements can move in bulk; resource-owning elements retain the
generated transfer and exactly-once cleanup path.

## Backend Boundary

The primary LLVM backend represents a unique owner's private handle as a
nullable pointer. It acquires object bytes through GTI's sealed process-memory
provider and releases them through the matching target family. Allocation,
selected construction, publication and rollback are separate verified-MIR
stages. Public wrappers are ordinary lowered GTI classes, not a stable namespace
or ABI. Native C++ objects passed through explicit interoperation retain their
own native construction and allocation/deallocation contracts.

The checked private upcast lowers to a consuming owner conversion only
after frontend semantics has proved the public base relation and polymorphic
destruction; C++ conversion rules never select the GTI operation.

The implemented shared-owner carrier has explicit strong-count, allocation and
adjusted-view state. Promotion, cloning, upcast and last-release cleanup consume
verified GTI facts; it is not a public `std::shared_ptr` ABI or host-defined
ownership policy.

This is lowering, not the GTI ABI or language definition. Smart pointers do not
cross the C runtime boundary. A C ABI cannot portably represent C++ template
instances, destructors, deleters, or shared ownership control blocks.

The frozen C++ backend uses a `std::unique_ptr`-shaped private carrier and its
existing native allocation family. Its `mir_object_allocation_v1` still separates
GTI constructor selection and rollback from byte acquisition. Replacement C++
`new`/`delete` hooks therefore observe different allocations than on LLVM; they
are not a cross-backend GTI allocation-observation contract. Both backends
consume the verified ownership and drop schedules. Neither a native allocator
nor a host smart pointer defines GTI raw-pointer ownership or manual lifetimes.

## Public Typed Allocation

`std.memory` provides a safe typed allocation boundary directly in `std`:

```gti
std::allocator allocator = std::allocator();
auto attempt = allocator.try_storage<Widget>(
    std::size_t(64), std::alignment(std::size_t(64)));
if (!attempt) {
  return 1;
}
mut std::storage<Widget> widgets = std::move(attempt).value();
widgets.construct(std::size_t(3), Widget(7));
Widget& value = widgets.get(std::size_t(3));
```

The public types are `std::allocator`, `std::storage<T>`, `std::alignment`, and
`std::alloc_errc`. They are ordinary source-defined standard-library policy;
the compiler does not recognize their spellings. There is no public `std::mem`
namespace, address accessor, manual deallocation, `new`, or `delete`.

`std::allocator` is initially stateless. `try_storage<T>(count)` requests
natural alignment, while the overload taking `std::alignment` requests a
nonzero power-of-two minimum. The effective alignment is at least
`alignof(T)`. A request returns
`expected<std::storage<T>, std::alloc_errc>` with these recoverable errors:

- `invalid_alignment` for an explicit zero or non-power-of-two alignment;
- `size_overflow` when the target cannot represent the element count, byte
  extent, or alignment padding; and
- `resource_exhausted` when the host cannot supply allocation or bookkeeping
  storage.

Zero elements is a successful allocation with capacity zero and no host
allocation. Failure is atomic: no storage owner or initialized slot is
published until both source-owned resource acquisitions have succeeded. A
nonempty request acquires object bytes first, then one metadata byte per slot
from the same process provider. Failure of metadata acquisition or validation
returns every acquired descriptor before reporting the error.

`std::storage<T>` is a move-only lexical owner of a typed object region and its
separately leased metadata region.
It retains capacity, alignment, slot-live state, and release authority as one
capability. It cannot be forged, copied or converted to an address. `release()`
performs early owning cleanup without detaching an unmanaged allocation.
Public `T` must not contain borrowed state. It need not be movable:
final-address `emplace` supports immovable objects, and moving the allocation
owner does not move its elements. `construct` requires a movable completed
value, while `relocate_to` requires both movability and structural relocatability.
Each in-bounds slot is either uninitialized or holds exactly one live
`T`. `construct` consumes one completed `T` and begins a slot lifetime,
`get`/`get_mut` return checked receiver-tied references, `destroy` ends one
slot lifetime, and `clear` ends all live slot lifetimes in reverse index order.
Owner destruction clears any remaining slots in the same order and then
releases metadata followed by object bytes.

A returned reference prevents storage mutation, movement, or destruction for
as long as the ordinary borrow analysis considers it live. Reconstructing an
index begins a new slot lifetime; a reference from the earlier lifetime cannot
be reused. The current implementation conservatively treats the whole owner as
borrowed rather than proving distinct dynamic slot indices.

Bounds, duplicate construction, uninitialized access, and uninitialized
destruction are defined runtime failures rather than allocation errors. The
public operation accepts an already constructed `T`; failure while constructing
that argument therefore occurs before the slot operation and follows ordinary
MIR cleanup without publishing a new slot lifetime. `emplace` forwards its
concrete argument pack into the final slot using the existing MIR constructor
preflight and partial-construction failure boundary. Failure preserves its
original identity and does not publish a live slot.
The complete rationale, provenance model, and
C++/Rust/Zig/Swift comparison are in
[ADR 022](../decisions/022-safe-typed-allocation.md).

## Bounded Arena And Pool Ownership

`std.memory` composes the typed storage owner into two ordinary GTI classes:

```gti
auto created = std::try_make_arena<Widget>(std::size_t(64));
if (!created) {
  return 1;
}
mut std::arena<Widget> widgets = std::move(created).value();
auto position = widgets.try_insert(Widget(7));
```

`std::arena<T>` and `std::pool<T>` require `std::movable T`, are move-only, and
carry the allocation owner directly. Their factories preserve the exact
`alloc_errc` result from typed allocation. A zero-capacity value succeeds and
is immediately full; insertion then returns the policy error `arena_errc::full`
or `pool_errc::full` rather than raising a runtime failure.

An arena keeps one monotonic `next` position. Successful insertion constructs
the completed value before incrementing `size`; `reset()` destroys every live
slot in reverse order and restarts at zero. A pool keeps a live count, chooses
the lowest uninitialized slot, and makes a checked erased slot reusable.
`clear()` destroys every live pool value in reverse slot order.

Positions are ordinary `size_t` values and carry no provenance or generation.
They identify the current slot only. Reset, erase, and destruction end the
corresponding slot lifetime, and later reuse may return the same number for a
new value. Checked access still rejects out-of-range and uninitialized slots,
but this first surface does not claim stale-handle detection. Retained element
references suspend all mutation and movement of the owning arena or pool under
the same conservative receiver-wide borrow rule as `std::storage<T>`.

The adopting constructors require a compiler-private, source-defined seal.
Only trusted standard-library factories can establish that the consumed
storage is freshly allocated and wholly uninitialized; application code cannot
forge the token or bypass the factories. The seal has no intrinsic behavior
and does not make either public class compiler-recognized.

## Programmable Resource Leases

`std.resource` separates four lifetimes that a C++ allocator usually blurs:

- **Keeping the resource alive.** `unsafe std::bind_resource(resource)` yields
  a `resource_ref<R>`, an ordinary checked shared borrow of the provider. Every
  owner built from it retains that borrow through its own cleanup, even when
  empty, so the provider cannot be moved, destroyed, or reached through a
  mutable method while any owner is live.
- **Mutating bookkeeping.** The protocol's `allocate` and `release` take a
  read-only receiver. A stateful provider mutates separately allocated
  bookkeeping through its own raw pointers inside `unsafe`. This is a provider
  obligation, not a new interior-mutability rule: ordinary fields of a shared
  resource stay read-only and no checked reference into the bookkeeping exists.
- **Owning regions.** A move-only lease owns exactly one region and its
  matching release authority. Sparse `resource_storage<T,R>` holds object and
  metadata leases; prefix owners need only their object region. Many leases
  from one resource coexist; none needs an exclusive borrow of the resource.
  Moving an owner transfers its region and release obligation without moving
  its elements.
  This includes taking an owner by value and moving that parameter through
  local bindings: the original provider dependency survives until the final
  owner's cleanup, not merely until the parameter's last source use. A function
  may also return a new owner constructed from a by-value resource binding;
  the returned owner retains the same provider borrow through its cleanup.
- **Borrowing objects in a region.** Element references and iterators borrow
  the owning storage, not merely the resource. They block growth, release,
  clearing and movement of that owner until their last use. Keeping the
  resource alive alone never justifies resetting or reusing a live region.

Who guarantees what:

| Guarantee | Enforcement |
| --- | --- |
| Binding requires explicit `unsafe` and cannot outlive the resource | static |
| Provider reset, move or mutable access while an owner is live | rejected statically (exclusive access against a live shared borrow) |
| Element references and iterators versus growth, release, clear and owner movement | rejected statically |
| Element type capabilities: relocation and growth need movable, relocatable elements; immovable elements use fixed-address storage | static |
| Destruction before region release; exactly-once element cleanup; constructor rollback | verified MIR lifecycle and cleanup |
| Count overflow, invalid alignment, region shape, slot bounds and initialization | dynamic checks, reported as `alloc_errc` or a runtime failure |
| Provider returns writable, aligned, disjoint regions valid until matching release; truthful identity; release retires exactly that region; no independent raw reset, reentrancy or race invalidates a live region | unsafe obligation of the provider, accepted once at the binding |

The optional raw-pointer audit may report findings inside a provider's
implementation. Warn reports findings without changing acceptance; Strict
promotes reported findings to errors, but neither mode proves raw validity or
changes the runtime operation. The binding obligations are listed in full in
[raw pointers](raw-pointers.md#explicit-resource-binding), and the library API
in [the standard library](standard-library.md#custom-resource-protocol).

## Standard-Library Storage

Built-in fixed arrays provide initialized inline storage with compile-time
length:

```gti
int values[4] = {1, 2, 3, 4};
```

Local array literals may initialize shared borrowed elements from different
owners, for example `std::string_view views[2] = {first.view(), second.view()}`.
Their actual dependency set protects both owners. Nested literals, copies and
by-value element reads retain that set; the array's static element type does
not establish ownerless contents. See `examples/194-borrowed-containers.gti`.
This also applies to ordinary records containing shared references: copying a
record element out of its local array preserves the external referent's
dependency without requiring the array itself to remain alive.

They are ordinary bounded values, not owning pointers or allocation handles.
They never decay to pointers, and their copy, move, and destruction traits
follow the element type. Initial publication from exact brace elements does
not itself copy or move the array. Each element must independently support its
written operation: fresh construction can initialize an element with deleted
copy/move constructors, while an existing lvalue requires copying and explicit
movement requires movement. The same rule applies recursively to nested braces
and `{}` default initialization. Constructors observe the final element address;
failure destroys only completed elements in reverse order. This does not give
the array copy/move capabilities its elements lack. A fixed-array declaration
still requires an initializer; it is never uninitialized inline object storage.
The same structural rule applies when the array is a
class field, including move-only and interface-implementing concrete element
types: the containing class inherits the array's copy, move, and cleanup
traits, and each constructed element owns one corresponding drop.
`std::array<T, N>` is already an ordinary source-defined wrapper over this
storage, with checked access and nominal cursors; it is not a future alias.

Partially initialized capacity requires a distinction between bytes and live
objects. Public `std::uninitialized<T>`, `construct_at`, `destroy_at` and
`relocate_at` provide that general boundary; their unsafe obligations are
specified in [raw pointers](raw-pointers.md). An application-defined owner may
use the same operations as the standard library, while checked references use
an explicit owner witness rather than acquiring permission from raw addresses.

`std::storage<T>` is now ordinary source policy over those facilities. Its two
leases own the object region and one metadata byte per slot from the same
provider. Source code validates descriptors, initializes metadata, checks
bounds and live state, performs final-address construction, and implements
relocation and shifts. It publishes a live slot only after successful
construction and retires the flag before destruction. A source cleanup guard
continues reverse traversal after a first destructor failure, preserving its
record; a second failure follows the existing terminal double-failure contract.
Metadata is released after all element cleanup, then object bytes are released.

The previous compiler-private `gti_internal::storage<T>` type and its
allocation/adoption/access/lifecycle intrinsics are retired. No native sparse
bitmap or specialized sparse drop loop remains. General typed operations still
carry exact semantic constructor selection, MIR cleanup recipes and unsafe
authority. Removing the sparse engine does not turn raw validity into a runtime
proof or remove checked owner loans.

Variadic construction retains GTI's existing bounds: final packs are immutable
by-value values, not C++ forwarding references. Copyable arguments may be copied
into a wrapper pack; a pack containing a move-only argument is one owned unit
consumed by its first whole-pack expansion. Sparse source policy checks the slot
before handing prepared arguments to the general final-address constructor.

Semantic visibility remains identity- and source-role-based. Applications
cannot name the private `gti_internal` namespace or recover private
capabilities through public signatures. This does not prevent ordinary
application owners from using the public lifetime and checked-reference APIs.

For containers whose live objects always form `[0, length)`, ordinary
`prefix_slots<T, Lease>` source policy adds one authoritative live count to a
raw buffer containing its resource lease, pointer and capacity. There is no
per-slot bitmap or metadata allocation. It publishes a count increment only after final-address
construction, retires an element before potentially failing destruction, and
uses source drain guards to preserve first/secondary failure cleanup. A process
or resource lease releases bytes after the live prefix has been drained. Sparse
storage remains a distinct policy for arbitrary initialized-slot patterns.
The private prefix-storage type, operations, construction-preflight instruction
and optimizer model are retired. S-ALLOC-09's admitted container migration and
recorded acceptance are delivered; later optimizer precision and new container
profiles have separate obligations, not an unfinished private-storage cutover.

## Source-Defined Vector

`std::vector<T>`, imported with `import std.vector;`, is now an ordinary GTI
class over the source-defined process-backed prefix owner. Its element type
satisfies `std::vector_element`: a layout-queryable type with either
failure-free relocation or an admitted move-constructible borrowed payload.
Growth, insertion and erasure transfer objects into vacant slots rather than
requiring assignment over live elements.
Construction-only owners such as an owning
record containing an optional string may therefore be vector elements and may
be cloned when their explicit clone contract permits it. Shared borrowed
payloads, including dynamic `std::string_view` values, payload enums holding
text views, and records containing shared references, retain their external
owners through checked storage. `std::meta::may_hold_borrow<T>()` reports
the structural possibility of such a dependency. The vector's storage uses
that fact to select tracked operations for payload enums; text retains its
existing tracked path. An element that holds borrows no field of its own type
names, such as a nested container whose elements borrow, is also kept through
tracked operations, so the vector holds what that element borrows (see
[Returning a container that holds borrows](#returning-a-container-that-holds-borrows)).
Other aggregate storage retains its existing policy with MIR checks for
unresolved stores.
Deleted-move elements remain rejected. The storage field makes the vector
itself move-only, so transfer uses `std::move` and an ordinary copy is rejected.
No frontend or backend phase
recognizes the public `std::vector` name to supply container behavior. The
separate hosted-entry rule validates the canonical
`std::vector<std::string>` nominal identity only as an accepted `main`
parameter and retains the exact source-defined startup append callable.

The checked output-parameter store accepts a payload enum made from the
caller's text view. The corresponding store of a struct built from that view
is currently rejected with GTI-S2045; the constructor's reference carrier
still lacks a proven caller-storage relay. This restriction does not permit an
unsafe store or an interpreter fallback.

Borrowed elements may depend on several distinct owners. Keeping the container
alive does not extend those owners' lifetimes: a later element use prevents
incompatible owner mutation or destruction. A direct by-value indexed copy
retains the external owners independently of the container's allocation.
An element reference instead keeps the container storage borrowed.

This stage has explicit restrictions. Copies obtained through a borrowing
adapter, including a span or iterator, conservatively retain the physical
source loan as well as the external owners; they cannot yet survive growth or
ending the source container's scope. Use a direct indexed copy when that
independence is required. Within a function, text may be stored in a container
the caller owns only if the caller passed that text in, or a part of it, as a
view: each call then accounts for the text it passes. Text the function
borrows from another argument or from its own locals has no owner the caller
can see there and is rejected (`GTI-S2045`), including when the function makes
a span of that argument and a helper stores what the span reaches; so is
storing such text in a global or through a lambda's capture (a text parameter
stored in a global is instead checked at each caller, which may pass only text
that outlives the global), passing owned text, or a
span that reaches it, to a constructor whose body stores it, and moving a
container that holds borrowed text into another. `std::swap` and
`std::exchange` move the borrowed text along with the container, and its owner
must stay unchanged while either container may hold it. Swapping such a
container with a global or through a reference field is rejected (`GTI-S2045`).
So is moving one into a call or constructor whose result may hold it in a way the
compiler cannot follow, such as `std::make_unique` or `std::make_shared`.

A virtual or overriding method may not keep text it was passed, or an object
that holds references (`GTI-S2045`), because a call through the base type cannot tell which override it reaches,
unless lifetimes [declare the store](#lifetime-parameters-and-elision). An
override may use the text until it returns, store a copy in a `std::string`, or
store text that lives for the whole program:

```gti
interface Sink { void add(std::string_view text) mut; };

class Recorder : public Sink {
public:
  mut std::vector<std::string_view> lines{};
  Recorder() = default;
  void add(std::string_view text) mut override {
    this.lines.push_back(text);       // GTI-S2045
    this.lines.push_back("literal");  // allowed
  }
};
```

This applies even when every call names the class directly. A
returned container may not hold text of a `mut` reference parameter
(`GTI-S2017`). Also, a class with a user-defined destructor cannot
receive dynamic borrowed text in a by-value text field through constructor
publication. Ordinary construction from ownerless text is allowed, but a
forwarded generic text pack has no ownerless guarantee and is rejected even
when its caller passes a literal (`GTI-S2045`). Records with
ordinary shared reference fields retain their existing checked cleanup support.
Removing these restrictions requires, respectively, independently proved
adapter-to-element content projection, signatures that say which argument's
owner a stored view depends on, and destructor receiver-field escape
contracts. Exclusive borrowed elements are outside this shared-element stage.

The initial surface provides default and size construction, `size`, `capacity`,
`empty`, `reserve`, `clear`, `push_back`, `emplace_back`, `pop_back`, indexed
`insert` and `erase`, and checked `at` and `operator[]` access. The size
constructor value-initializes each
element and therefore succeeds only when the concrete element type is default
initializable. Unlike C++, both `at` and `operator[]` retain GTI's checked
storage failure. The separate `unsafe get_unchecked(index)` and
`unsafe get_unchecked_mut(index)` APIs omit the index check; their caller must
prove `index < size()`. Their references retain the same checked owner loans,
so unsafe indexing does not permit mutation, growth or movement through a live
element borrow. `string`, `array`, `span` and `mutable_span` provide the
corresponding read-only accessor, and mutable owners/views provide the
exclusive accessor. A string's hidden NUL is outside the allowed index range;
an empty sequence or zero-length fixed array has no valid unchecked index.

`emplace_back(arguments...)` forwards one final by-value pack through source
prefix policy to owner-aware construction, which executes the selected constructor
in its final slot. It returns a writable receiver-tied reference to
that element. The reference prevents reserve, push, clear, movement, or another
mutable vector operation until its loan ends. This API avoids an intermediate
element value but deliberately does not promise C++ forwarding-reference
behavior; copyable arguments may be copied at the method boundary, while a
move-only pack is consumed once.

The read-only iterator retains one checked read-only reference to the backing
storage. `begin_mut()` returns a distinct move-only mutable iterator that
transfers the range's exclusive storage capability and uses checked mutable
dereference. The range statement adds its dedicated parent range loan and
per-iteration element child; an owned vector temporary may be transferred into
its hidden loop owner. Reserve, push, clear, movement, and every other
overlapping owner operation are rejected while the mutable range is active.
This is conservative whole-owner invalidation exclusion, not a
container-specific invalidation trait. Read cursors already provide backward
and signed random-access movement plus exact sentinel distance; iterator-position
insertion/erasure and additional category relationships remain separate work. Read-only and mutable single-owner spans
share the same prefix owner and retain checked owner dependencies.
`std::vector` itself always uses the process allocator; programmable placement
is provided by the separate `resource_vector` described under
[programmable resource leases](#programmable-resource-leases). The bounded read-only single-owner span is described below.

## Owning Text

`std::string_view` is a counted read-only view. A literal-backed view is an
independent trivial value over static storage. `std::string::view()` produces
a dynamic view carrying one compiler-tracked read-only dependency on that
string's character storage. Both forms support `size()`, `empty()`, checked
read-only indexing, and the sub-view operations `substr`, `remove_prefix` and
`remove_suffix`, whose results keep the source's owner dependency (see the
[standard library](standard-library.md)). These apply equally to a named view and to a view produced
by a call in the same expression, as in `text.view().size()`,
`record.name().empty()` or `entry.first.view().size()` over a range element;
the call's owner dependency stays live for the whole expression, including a
temporary owner such as `std::string("tmp").view().size()`.

`std::string`, imported with `import std.string;`, is an ordinary nominal GTI
class over the source-defined terminated-prefix owner. Its shared character
prefix includes one initialized trailing NUL, excluded from logical size and
capacity. Zero-capacity empty strings use an immutable static terminator without
allocation; clearing a reserved string retains its region and terminator.
It supports construction and
append from a string view, capacity management, checked read-only and mutable
indexing, clear, comparison, explicit `clone()`, and read-only structural
iteration. Its source-defined iterator retains a checked read-only storage
borrow, so a live iterator prevents mutation, replacement, or movement of the
string. Because its source-defined storage owns its region and live prefix,
the compiler derives a move-only lifecycle for the class. This avoids a hidden allocation on
assignment; duplication is visible at the call site as `value.clone()`.

Dynamic views may be copied among local bindings and relayed from one exact
read-only parameter or receiver. Concrete generic instantiation derives this
same return dependency after substituting the exact parameter and return
types. A literal-backed argument remains an ownerless static view and needs no
runtime loan; a dynamic argument transfers its existing owner dependency to
the result. That retained loan prevents mutation, movement, or destruction of
the owner until the last local carrier ends. A recursive call relays what its
function relays, so a function whose returns reach a call to itself, directly
or through other functions, relays the parameter its other returns relay, and
its result is ownerless when they are:

```gti
std::string_view first(std::string_view s, int n) {
  if (n == 0) {
    return s;
  }
  return first(s, n - 1);  // relays s, as the first return does
}

std::string line{"count = 42"};
std::string_view head = first(line.view(), 3);  // views line
```

A virtual call relays what its root declaration relays in the receiver's
instance of the root's class, whichever override dispatch selects, so an
override's text result keeps its root's contract. An interface method or other
root that relays nothing returns ownerless text in every override: a literal,
a stored view, a lambda's or another call's ownerless result. Returning a view
of an owned string there reports `GTI-S2045`. A root whose body relays its
receiver or a parameter lets each override relay the same or return ownerless
text, and the call keeps that owner borrowed even when the selected override
returns a literal. A call through a root that relays nothing relays nothing,
so an erased callable whose call operator returns it, a user-defined one or
`std::function`, returns ownerless text too.

An overloaded operator's text result relays as a method's does. A call
operator or `operator[]` whose returns relay its receiver or a parameter keeps
that owner borrowed while the result is used, so `holder(line.view())`
prevents mutating `line` until its last use, and a literal-backed argument
relays nothing.

Dynamic text views retain the dependencies of their actual values. Direct local
replacement, shared container elements, and local fixed-array literals can
retain several possible external owners. Copying an element preserves those
owners; it does not turn the view into an ownerless value. A direct indexed
copy may outlive the array or container when every external owner remains
live. Copies through adapters conservatively retain the adapter's physical
storage borrow as well.

Consuming iteration with `std::move(values).into_range()` currently requires
`std::relocatable<T>` and an independent owned result from `take_next()`.
A relocatable representation alone does not satisfy that second requirement:
a borrowed text view is rejected by the consuming-range check.
Shared borrowed elements support ordinary iteration and indexed reads, but
consuming them needs a future owner-aware value-extraction operation that
transfers external dependencies and retires the source element exactly once.
The shared-container support does not relax the raw `std::take_at` contract.

An indexed array parameter can therefore supply a returned view's dependency.
Nested arrays and array copies preserve the same dependency set. Neither a
helper call nor a copy permits a reference to outlive its external owner.
Indexed replacement of a text element is an ordinary store: `slots[0] =
owner.view()` keeps the owner borrowed while the array is used, and a later use
after the owner ends is `GTI-S2017`. A global or static may not hold text that
borrows a local owner of the storing body (`GTI-S2045`); see
[text views are borrows](#text-views-are-borrows). These rules are checked
before LLVM emission.

#### Text views are borrows

A `std::string_view` or `c_string` borrows its owner, as `T&` does, and the
borrow checker checks it like any reference: a use after the owner ends,
changes or moves is `GTI-S2017`. This is the Rust model (`&'a str`), decided
by signatures only. Owner direction (2026-12-10, L-OWN-02 phase 4) replaced
the earlier rule that text kept beyond a call must be ownerless: the compiler
no longer infers "ownerless text" obligations for parameters or fields.

- Text kept only in locals that the owner outlives is accepted: a function
  that stores its text parameter in a local struct, a local record holding a
  local owner's text, or a local text field reassigned through a mutable
  alias. Reading it after the owner ends is `GTI-S2017`.
- A function that stores its text parameter somewhere is described by its
  store summary, and each caller is checked against it. A function, closure
  or constructor that keeps a parameter's text in a global therefore rejects
  the caller that passes a local owner's text (`GTI-S2045` at that call),
  through forwarding functions too; a literal argument is accepted.
- A global or static may not receive text that borrows an owner of the
  storing body (`GTI-S2045`), whether directly, through a reference to the
  global, through an accessor's result (a value or a returned reference),
  as a whole text value, or through a field read whose field holds the
  owner's text. A direct read of a field that holds only literal text stays
  storable.
- A function's text result, and what a callee keeps from a reference
  argument, borrows everything that argument holds, not one field of it, as a
  Rust signature with one lifetime does. `secondOf(pair)` that returns a
  literal field of a `Pair` also holding an owner's text cannot be kept in a
  global (`GTI-S2045`).
- A returned view or aggregate must keep its owners alive. A view of a
  local owner cannot be returned. MIR reports an expired dependency as
  `GTI-S2017`.
- A call whose stores are unknown and that receives both a mutable
  destination this body owns and text borrowing this body's owners is
  `GTI-S2017`; literal and parameter text are exempt. A value that can hold a
  borrow (text or any other), read with unknown owners after one of the
  body's local loans has ended, is rejected with `GTI-S2017`. A source
  destructor that can observe a stored borrow requires it to remain valid
  through scope exit or replacement, including cleanup of owned elements. Reads through a raw dereference, which `unsafe` code answers for,
  and of storage the caller supplied through a reference parameter are not
  counted. A value whose type cannot hold a borrow is never unknown, however
  it was made, as a Rust value of a `'static` type outlives the borrows it
  was made from. That covers a closure that captures only such values by
  copy or move, and a unique owner of a polymorphic class whose own members
  hold no borrow: a unique allocation cannot keep borrowed state
  (`GTI-S2018`), so a derived object behind it adds none, as a Rust
  `Box<dyn Trait>` is `'static`.

```gti
struct Label { std::string_view text; Label(std::string_view text) : text(text) {} };
mut std::string_view kept = "";
void keep(std::string_view text) { kept = text; }
void local(std::string_view text) { Label saved{text}; }  // local only

void run() {
  std::string owner{"dynamic"};
  local(owner.view());  // valid: nothing outlives owner
  keep(owner.view());   // GTI-S2045: keep stores the text in a global
  keep("literal");      // valid
}
```

A constructor can keep a view of a shared reference when the class has a
single view field and the field and reference name the same class lifetime.
For example, `Computed(std::string&<a> owner) : text(owner.view()) {}` can
initialize `std::string_view<a> text` in `Computed<lifetime a>`. The owner
must remain available through the last use, including observable cleanup.
Omitting the lifetime relationship is rejected.

Some source forms still lack a representation in the loan model.

- copying a dependent field out of its value, a second owner in one value, a
  reference result into a dependent value that is not to a field, binding a
  dependent payload by reference, and a value whose owners cannot be named;
- an init-capture of an unnamed view, `[text = owner.view()]`.

A value holding a local owner's text carries the dependency through stores
and calls. A callee that keeps the text in longer-lived storage imposes
that obligation on its callers.

Owner-aware final-address construction is a separate checked publication path:
`std::construct_owned_at` can retain an argument's external dependencies in
the supplied storage owner, as exercised by `owned_construction_text_field`.
This path currently excludes classes with user-defined destructors, as described
under Source-Defined Vector above. Moving a view does not move its owner, and
conditional expressions cannot erase a dynamic operand's dependency.

A conditional with two `std::string_view` arms can select a dynamic view,
as in `length(hidden ? "" : path.view())`. Only the selected arm runs.
The result keeps all possible owners borrowed through its last use, including
when passed to a read-only reference parameter. An arm that makes its view
through a reference, as in `custom ? text : theme->view()`, keeps the
referenced owner (`theme`) borrowed, just as assigning that view would; the
reference itself ends with the arm. A later argument cannot
consume or mutate a possible owner. The usual escape checks still apply to
a returned or stored view. A constructor can initialize an owning field
directly from the selected text, as in `key(page ? path.view() : "")` for
a `std::string key`. The field constructor must consume the view without
retaining it. This also permits user-defined destinations proven unable
to carry the borrow. A conditional that would initialize a view field
or a wrapper retaining text still receives `GTI-S2051`. The same restriction
applies to default field initializers and other borrowed result types.

A method that writes a text parameter into its receiver, or through one of its
receiver's reference members, keeps the caller's text there: the caller's
owner stays borrowed while the object is used, and a later use after the owner
ends is `GTI-S2017`.

### Text a lambda captured

A copy or move capture of a `std::string_view` or `c_string` holds the view its
closure copied, and a capture is never a lifetime origin. When the captured
binding holds ownerless text, the capture holds that same ownerless text. A
binding holds ownerless text when it is an immutable local view whose
initializer is a string literal, static or thread-local text, or another such
binding, through grouping, `std::move` and both arms of a conditional. A copy
or move capture of such a binding, including a capture of another such
capture, holds ownerless text too.

Inside the lambda that text is like any other literal: it may be stored, passed
to a call that keeps it, and returned. A lambda that returns it produces
ownerless text, which its callers may store and return as well.

```gti
std::string_view name = "Agency";
auto get = [name]() -> std::string_view { return name; };
mut std::string_view kept = "";
kept = get();                          // valid: the result is ownerless
```

Every other captured view keeps an owner the compiler cannot name in the
signature. That includes a view of an owner, a formal or a local copy of one,
and a mutable local view, even while it holds a literal. A lambda that returns
such text, directly, through a local view, through a call that relays it or
through another lambda over it, produces text that borrows what the closure
captured.

A closure over a dynamic view keeps that view's owner borrowed for each use of
the closure, and so does each call result, local or copy that holds its
captured text, exactly as a copy of the view itself would. The owner may
change once the last of those uses is done; changing, moving or replacing it
while one is still used reports `GTI-S2017`. Such text may be assigned into
an existing binding, including one of a wider scope; a use of that binding
after the owner ends is `GTI-S2017` (L-OWN-02 phase 4).

```gti
mut std::string owner{"dynamic"};
std::string_view view = owner.view();
auto name = [view]() -> std::string_view { return view; };
std::println(name());                  // valid: used in an expression
std::string_view local = name();       // valid: keeps owner borrowed
mut std::string_view other = "";
other = name();                        // valid: keeps owner borrowed too
owner.append("!");                     // GTI-S2017: local is used below
std::println(local);

std::string_view leak(std::string_view input) {
  auto copy = [input]() -> std::string_view { return input; };
  return copy();                       // GTI-S2045: no owner to relay
}
```

Appending after the last use of `local` and of `name` is valid.

Returning it from a function reports `GTI-S2045` at the return, because
no signature names the capture's owner. Storing it, in a local field, array
element, payload or optional, a global, or through a reference, is checked
as a borrow store (L-OWN-02 phase 4): a store into a local the owner outlives
is valid, a store into a global of text borrowing a local owner is
`GTI-S2045`, and a lambda body that stores its captured view into caller
storage is checked at each call through the lambda's store summary.
A local construction may retain that text while its owner lives. A returned
field needs a supplier in the result lifetime (`GTI-S2017`). A generic function that returns what a
callable argument returns rejects that return in the instance that receives
such a lambda, and forming a GTI invocation pointer from it, as
`std::function_ref` does, is rejected because the erased call has no
result-origin contract to carry the text. A local view that is ever given such
text holds it for its whole scope, so a return of that view is rejected even
where it precedes the assignment. A lambda that returns a literal or other
ownerless text, such as a captured record's text field, stays storable and
returnable.

Owner decision (2026-12-05): a capture of a binding that holds ownerless text
holds ownerless text, as a borrowed reference with a static lifetime does
across a closure boundary in Rust. This replaces the earlier rule that every
captured view, literal-backed included, had an owner the compiler cannot name.
A mutable local view stays conservative until value-flow tracking can show that
it only ever holds ownerless text.

Owner decision (2026-10-27): a lambda's result over a captured view keeps that
capture's owner borrowed, with the non-lexical extent the view itself has, so
local use stays sound after the owner changes. A reference or callable view
of the closure, such as `std::function_ref`, keeps the owner borrowed too. A
closure copied into owning erased storage, such as `std::function`, a
container or a field, does not yet keep it borrowed; that remains future work.
L-OWN-02 phase 4 (2026-12-10) superseded the rule of this decision that such
results stay in local use and cannot be reassigned: the result is an
ordinary borrow of what the closure captured, checked wherever it goes.

### Objects that hold references, in a container

A container borrows whatever the references in its objects refer to, from the
store that puts an object in it until its last use:

```gti
mut std::vector<Editor> editors{};    // Editor holds a `mut Label&`
if (edit)
  editors.push_back(Editor(label));
label.grow();                         // GTI-S2017 if `editors` is used later
```

This holds however many references an object has, whether or not they are
`mut`, and wherever the store is. Storing an object with a `mut` reference to
something the container may already hold a `mut` reference to is rejected,
including a store that a loop repeats. A loop over a range can store a `mut`
reference to each element, because [its elements
differ](ranges.md#keeping-a-view-of-an-element).

What is read through a reference field, as in `tag.label.text()`, borrows the
field's referent. It may outlive `tag` unless the field is `mut`, where it
borrows through the object that holds it.

### Returning a container that holds borrows

A by-value result may hold borrows where no reference field of its own type
reaches them: the elements of a container, a nested container, an enum payload
or a type argument of any generic owner. Its signature names their suppliers
exactly as a borrowing record's does:

```gti
std::vector<Guard<a>> guards<lifetime a>(int&<a> x) {
  mut std::vector<Guard<a>> items{};
  items.push_back(Guard<a>(x));
  return items;
}

std::vector<Guard> elided(int& x);       // the sole borrowed input supplies it
std::vector<Guard<_>> inferred(int& x);  // `_` is elided too
```

An omitted result region follows the [elision rule](#lifetime-parameters-and-elision):
the sole eligible input or the method receiver. Inputs that hold such borrows
by value count as eligible, so `std::vector<Guard> pass(std::vector<Guard> v)`
relays what `v` holds. With several eligible inputs and no named region, the
result is ambiguous (GTI-S2017) and must name its suppliers, as in
`std::vector<Guard<a>> two<lifetime a>(int&<a> x, int&<a> y)`.

The views may be of any part of what an input lends: a field, an element, the
pointee of an owned `std::unique_ptr`, or what an accessor returned. The sole
input may be a `mut` reference. The result then keeps the owner exclusively
borrowed, so the owner cannot even be read until the result ends:

```gti
std::vector<Guard> all(Store& store) { return guards(store.items[0u64]); }
std::vector<Guard> next(mut Store& store) { return guards(store.advance()); }
```

A method's elided result borrows the receiver when the receiver's class holds
no borrows itself, and for every interface or virtual method:

```gti
class Store {
  mut int value = 1;
public:
  std::vector<Guard> all() { return guards(this.value); }  // borrows the Store
};
```

In a class that does hold borrows, and in a generic class, an elided result
relays what the receiver holds, as described below. Write
`std::vector<Guard<this>>` to return views of such an object's own storage. An
override must take its result from the same inputs as its base (GTI-S2042). A
lambda states no suppliers for such a result, so it cannot return one that
borrows its parameters or captures (GTI-S2017).

A result that holds borrows only through a type parameter elides no region:
what it holds comes from the type argument. In
`std::vector<T> passed<T>(std::vector<T> items, int& count)` only `items`,
whose type mentions `T`, supplies the result, so `count` may change while the
result is live. A method such as `std::vector<T> make<T>()` does not borrow its
receiver either. Rust reads these signatures in the same way.

A function with a parameter pack takes its suppliers from each call's
concrete lanes. Such a function skips the ambiguity check, as a pack function
returning a borrowing record does, so the result borrows every eligible input
of the call. `std::vector<Plain> collect<Args...>(int& x, Args... args)`
called as `collect(n, Plain(m))` keeps both `n` and `m` borrowed, whichever
of them its body returns. A method's elided result follows the receiver
instead, so a method with a pack cannot return what its lanes hold without a
named region (GTI-S2085).

A result may also carry what a method's receiver, or the referent of a
reference parameter, already holds without borrowing that receiver or
referent. Rust's `fn clone(&self) -> Vec<T>` and `mem::replace(&mut T, T) -> T`
relay the regions of `T` in the same way. A copy returned by `items.clone()`
keeps the elements' referents borrowed, not `items`, so it may outlive `items`.
After `Shelf old = std::exchange(left, Shelf());`, `left` may change while `old`
is live. The caller takes what the result holds from the callee's body. When it
cannot see the body, the result's owners are unknown and using it is rejected.
A virtual call keeps the object borrowed instead, and with it what the object
holds.

Such contents are relayed only when the result's type cannot refer to the
receiver's or referent's own storage. If it can, the body must name that input
as a supplier, or the return is rejected (GTI-S2017 or GTI-S2085).

A reference parameter that the result region names, as in
`std::vector<Plain<a>> copy<lifetime a>(std::vector<Plain<a>>& items)`,
supplies what its referent holds in the same way: the result keeps every
borrow the referent holds, not the referent, so the copy may outlive
`items`. This holds when the callee's body returns something from the
parameter. When it returns nothing from it, the caller keeps the referent
borrowed, as the signature says. When the result's type can refer to the
referent's storage, the caller keeps the referent borrowed too.

Sometimes the callee's body does not show which input the result came from.
The body
`std::vector<Plain<a>> take<lifetime a>(mut std::vector<std::vector<Plain<a>>>& v)`
returning `std::exchange(v[0], std::vector<Plain<a>>())` is one example. The
caller then keeps every supplier borrowed. The result also carries what each
reference supplier's referent holds, so after `auto r = take(v);` the owners of
`v`'s elements stay borrowed while `r`, or anything `r` moves into, is live.
An unknown origin never counts as an empty one. The callee may relay a
reference parameter's contents in this way only when its result region names
that parameter's contents. In the elided
`std::vector<Plain> take(mut std::vector<std::vector<Plain>>& v)` the
reference itself is the only eligible input, so the same body is rejected
(GTI-S2085). Rust rejects the elided form too (E0106). A method with no
other input relays what its receiver holds in the same way: after
`auto r = h.take();`, where `take() mut` in `Holder<lifetime a>` returns
`std::exchange(this.items[0], std::vector<View<a>>())`, `r` keeps the owners
of the taken elements borrowed and `h` may change.

A function may forward a borrowing input to another function that returns
such a container. The input may be a by-value carrier parameter, as in
`outer(Plain p) { return inner(p); }`, one lane of a parameter pack, as in
`return emplaced(args...);`, or a generic `T t` instantiated with a borrowing
type. The forwarded result holds what that input holds, and the outer caller
keeps the same owners borrowed. A container taken out of a local's element
with `std::exchange(v[0], ...)` holds what that element held, so it keeps the
element's owners borrowed, not `v`. A carrier built from a shared reborrow of
an owner's element, as in `int& x = owner[0];` followed by `wrap(Plain(x))`,
keeps `owner` borrowed while the result is live.

The body may return such a value only when every element dependency comes
from a named supplier. An element that borrows a local, or an input the
region does not name, is rejected (GTI-S2017), whether or not its destructor
reads the borrow.

A caller keeps every named supplier borrowed while the result, or any element
of it, is live. That includes the elements' cleanup when the container drops:

```gti
mut Owner owner{};
auto items = guards(owner.n);
owner.n = 2;              // GTI-S2017: `items` is used or dropped later
```

The same holds for a temporary result until its full expression ends, also
when it moves into another temporary, as in `Bag(guards(n)).count()`. A
function that takes the container by value, returns no borrow and has nowhere
to store one frees the owners when it returns, so `take(guards(n)) + set(n)`
is accepted. A conditional expression such as `first ? guards(a) : guards(b)`
keeps the owners of both arms borrowed. The rule also covers an element copied
out of a temporary (`Plain p = plains(n)[0];` keeps `n` borrowed while `p` is
live), and for a result relayed through further calls. A reference into a
temporary container cannot outlive its full expression (GTI-S2045). A
consuming method's result, such as `std::vector<Plain<a>> take() &&` in
`Index<lifetime a>`, holds what the consumed receiver held, never the
receiver's own storage.

An element holding a `mut` reference makes the result an exclusive borrow of
its supplier: the caller may neither read nor write that supplier while the
result is live. A result whose elements hold both kinds keeps each supplier at
its own access. The rule is structural and names no library type. Like Rust,
it assumes that a type argument holding a borrow is stored, so `Tag<Guard>`
keeps its supplier borrowed even when `Tag` stores only an `int`, as Rust
assumes for `PhantomData<T>`. A class with no storage at all keeps no value of
its type arguments: an interface such as the target of
`std::move_only_function<void(mut int&)>`, a reflection descriptor such as
`std::meta::type<T>`, or a tag with no fields.

Moving such a value into other storage moves its borrows with it. After
`outer.push_back(std::move(inner))`, `outer` keeps the owners of `inner`'s
elements borrowed for as long as `outer`, or anything it is moved into, is
live. The same holds for `insert`, `emplace_back`, assignment to an element,
moving or swapping whole containers, and deeper nesting:

```gti
mut std::vector<int> owner{};
owner.push_back(41);
mut std::vector<View> inner{};
inner.push_back(View(owner[0]));
mut std::vector<std::vector<View>> outer{};
outer.push_back(std::move(inner));
owner.clear();            // GTI-S2017: `outer` is read below
return outer[0][0].get();
```

Assigning a new container to a variable replaces what the variable keeps
borrowed. After `kept = views(owner[0]);` the earlier owners may change, and
`owner` stays borrowed while `kept` is used. When the assignment is on one
path only, the owners of both values stay borrowed.

A body may not move such a value holding a borrow of its own locals into a
caller's container (GTI-S2045), nor return it inside a nested container
(GTI-S2017). A call whose stores cannot be determined, but which receives
such a value and can write to storage, is rejected (GTI-S2017). The
compiler does not assume that the call stores nothing. Containers that keep
their elements without tracked storage, currently `std::deque`, `std::list`,
`std::forward_list` and `std::unordered_map`, therefore reject such elements,
even while their owners stay unchanged. `std::map` and `std::ref_cell` also
reject them, for a separate reason. `std::unique_ptr` keeps them:
`std::make_unique<std::vector<View>>(std::move(inner))` holds `inner`'s
borrows as `inner` did. A lambda that moves such a value into a container it
captures by reference, as in `[mut &outer](std::vector<View> in) -> void {
outer.push_back(std::move(in)); }`, makes the captured container keep those
borrows, as a direct `outer.push_back` would.

A method result of this kind cannot yet borrow the receiver's own fields
(`std::vector<Plain> view()` storing `Plain(this.x)` is rejected,
GTI-S2017). Nor can a free function's result borrow a field of a reference
parameter's referent: `std::vector<Plain> view(Counter& c)` storing
`Plain(c.n)` is rejected (GTI-S2017). A borrowing record result may do both,
and Rust accepts the equivalent `fn view(&self) -> Vec<Plain<'_>>` and
`fn view(c: &Counter) -> Vec<Plain<'_>>`.

### Owner-tracked view fields

A constructor that stores references and also takes text by value to store
in a field requires evidence that the text has no local owner (`GTI-S2045`).
A literal or an immutable static text parameter suffices. This applies to
declared constructors and designated bindings alike. The stored-reference
contract cannot yet express a separate dynamic text owner alongside the
reference suppliers. When storing an entire record or enum, GTI checks the
field and payload types recursively. A nested ordinary text view can still
carry a dynamic owner even if a particular instance was created from a
literal. Declare those nested views with the static text qualifier when
they are always ownerless. An owning string needs no such proof.

A value may hold a view of a named local owner in a direct text field when
the value stays in the body that creates it. A constructor whose initializer
stores a text parameter, or a designated list, then publishes the argument's
owner dependency at that field instead of rejecting the argument:

```gti
std::string input{"token text"};
Token token = Token(input.view(), 3);       // token.text views input
auto inferred = Token(input.view(), 3);    // the same owner dependency
Diag diag{.text = input.view(), .line = 2}; // so does diag.text
std::string_view head = token.text;         // a view of input as well
```

The dependency belongs to the value, not to its type. A `Token` over a literal
is ownerless and keeps every capability: it may be stored, passed, returned or
used as a method receiver. A value with a dependency:

- may initialize a local binding, be copied into another local (both carry the
  one dependency) or be moved;
- yields, when its published field is read, a dynamic view of the same owner;
  a direct read of another text field that holds literal text stays
  ownerless;
- keeps its owner borrowed read-only until its last carrier ends, so the owner
  cannot be mutated, moved or destroyed while the value is live.

It may also be passed to a function, by value or by reference, or call a
method, when that function keeps the field's text within the call:

```gti
uint64_t width(Token token) { return token.text.size(); }
void keep(Token token) { kept = token.text; }   // kept is a global view

width(token);       // valid: the text stays within the call
token.text.size();  // valid
keep(token);        // GTI-S2045: keep lets the text outlive the call
```

A function that keeps a formal's or the receiver's text, by storing it,
passing it to a function that keeps it, or letting the whole formal escape,
is described by its store summary, as any borrow is (L-OWN-02 phase 4). Each
caller is checked against that summary: `keep(token)` would put `input`'s
text in a global. No ownerless obligation is inferred from the body.

A function that returns a text field relays it: the caller's result borrows
what the argument or receiver holds.

```gti
std::string_view first(Token token) { return token.text; }
std::string_view name() { return this.text; }    // a Token method

std::string_view view = first(token);  // valid: views input, as token does
token.name().size();                   // valid
kept = first(token);                   // GTI-S2045: the result views input
kept = first(Token("literal", 1));     // valid: the result is ownerless
```

The signature decides, as in Rust with one lifetime per argument: the result
borrows everything the argument holds, not only the field it returns. A
function returning a literal field of a value that also holds an owner's
text still keeps that owner, so its result cannot be kept in a global
(`GTI-S2045`). A recursive call relays what its function relays, as
`textOf(Token t, int n)` returning `t.text` or `textOf(t, n - 1)` does. A
recursion that permutes its formals may return any of them, so its result
borrows every argument's owner:

```gti
std::string_view pick(Token a, Token b, int n) {
  if (n == 0) {
    return a.text;
  }
  return pick(b, a, n - 1);  // a deeper call returns b.text
}

pick(Token("ab", 1), Token("xyz", 2), 1);  // valid: returns "xyz"
pick(Token("ab", 1), token, 1);            // valid: keeps input borrowed
```

Literal-backed values hold no owner, so existing calls are unaffected. Inside such a function, reading the field gives a dependent view
of whatever the caller passed.

A payload enum's text payload holds a local owner's text the same way. The
construction publishes the dependency at that payload, and a `switch` that
observes the value binds a dependent view of it:

```gti
enum Lexeme { word(std::string_view text), count(int value) };

Lexeme lexeme = Lexeme::word(input.view());   // the payload views input
switch (lexeme) {
case Lexeme::word(text): std::println(text); break;   // a view of input
case Lexeme::count(value): break;
}
```

Such a value follows the class rules above: it may initialize, copy or move a
local, and it keeps its owner borrowed while it is live. Only the published
payload depends on the owner; another text payload of the same construction
stays ownerless. A generic enum's instance publishes the same way. In this
release a dependent payload value is only observed by a `switch`: it is not
yet passed to functions, consumed by `switch (std::move(value))`, or bound by
an `auto&` pattern at the dependent payload.

A temporary holds the dependency within its expression. Reading its published
field, passing it to a function that relays the field, or calling a method
that returns the field gives a view of the owner rather than of the
temporary. The view may therefore outlive the temporary, and the owner stays
borrowed while the view is live:

```gti
std::string_view head = Token(input.view(), 1).text;      // views input
std::string_view relayed = first(Token(input.view(), 2)); // views input
Token(input.view(), 3).name().size();                     // valid
kept = Token(input.view(), 4).text;                       // GTI-S2045
kept = Token("literal", 5).text;                          // valid: ownerless
```

A temporary over literal text has ownerless fields, which may be stored or
returned.

A function that returns a fresh value of its return type whose text field
holds one of its text parameters relays that parameter, as a constructor
does. It may build the value directly or return a call of another such
function. Each call's result holds the argument's text in that field:

```gti
Token makeToken(std::string_view text) { return Token(text, 1); }

Token made = makeToken(input.view());          // made.text views input
std::pair<std::string_view, int> p = std::make_pair(input.view(), 1);
kept = makeToken("literal").text;              // valid: ownerless
kept = made.text;                              // GTI-S2045
```

A generic function relays the same way after substitution, as
`std::make_pair` and `unexpected` do. Using the parameter's value any other
way inside the function, for example keeping it in a local and returning
that, publishes no relay, and neither does a recursive call whose result has
a text field.

A base initializer may forward a view into an inherited field. A factory
returning the derived object passes that dependency to its caller. Reading
the field while its owner is live is valid. Using the view after its owner
ends is rejected, including when a destructor observes it. An unnamed
temporary cannot provide an owner beyond the end of the statement.

A method or function that returns a reference to text, such as
`std::string_view& ref() { return this.text; }`, `T& get()` over a text field,
or `expected::error()`, gives the text that the reference designates. Text read through the reference
borrows the receiver, so a value that holds only literal text may store what
it reads, and one over a local owner may not store it in a global
(`GTI-S2045`). A
temporary cannot yet be the receiver of such an accessor (`GTI-S2081`).

A method of a non-generic class whose returns all designate one text field of
its read-only receiver relays that field. On a dependent value, reading
through its result gives a view of the owner, as reading the field does. A
view copied from it keeps the owner borrowed and, unlike a field read, the
value as well, because the reference that produced it borrows the value. A
function that only reads through such an accessor may take a dependent
value; one that stores what it reads may not:

```gti
Token literal = Token("literal", 1);
kept = literal.ref();                     // valid: ownerless
Token token = Token(input.view(), 2);
std::println(token.ref());                // valid: views input
std::string_view copy = token.ref();      // keeps input and token borrowed
kept = token.ref();                       // GTI-S2045
```

A method that returns another such accessor's reference of its read-only
receiver, as `std::string_view& alias() { return this.ref(); }` does, relays
what that accessor relays. Since L-OWN-02 phase 4 a dependent value may also
call other reference accessors, such as `int& kindOf() { return
this.kindRef(); }`: what they return borrows the receiver. A function that
stores text read through one into a global still rejects a caller passing a
value over a local owner (`GTI-S2045`).

The methods of a generic class follow the same rules in each instance whose
fields are text. A method whose returns all yield one type-parameter field of
its read-only receiver, by value or by reference, relays that field. A method
that stores such a field elsewhere is described by its store summary, which
its callers are checked against; an instance whose field is not text is
unaffected:

```gti
class Box<T> {
public:
  T value;
  Box(T value) : value(value) {}
  T name() { return this.value; }
  T& get() { return this.value; }
  void save(mut T& out) { out = this.value; }
};

Box<std::string_view> box = Box<std::string_view>(input.view());
std::println(box.name());                 // valid: views input
std::string_view got = box.get();         // keeps input borrowed
box.save(out);                            // GTI-S2045
Box<int> number = Box<int>(5);
number.save(count);                       // valid
```

#### Payload-enum fields

A class may hold the text in a payload of one of its payload-enum fields. A
constructor initializer that stores a by-value text formal as one payload of
the field's construction, as in `word(Word::text(text))` or
`state(Slot<T>::full(std::move(value)))`, publishes each call's argument at
that payload of that field, as it would at a text field:

```gti
enum Word { text(std::string_view value), none };
class Line {
public:
  Word word;
  int column;
  Line(std::string_view text, int column)
      : word(Word::text(text)), column(column) {}
};

Line line = Line(input.view(), 3);        // line.word's payload views input
switch (line.word) {
case Word::text(value): std::println(value); break;   // a view of input
case Word::none: break;
}
Word word = line.word;                     // GTI-S2045
```

A `switch` on the field observes the payload, which binds a dependent view.
The field cannot yet be copied or moved out of its value. The value may be
passed to a function or call a method that keeps the payload within the call.
A read-only reference binding that a whole `switch` arm returns relays the
payload by reference, as an accessor of a text field does. The `switch` may
name the field or call an accessor that returns a reference to it, a
read-only method with no arguments whose every return is `this.field` (or
another such accessor), as in `switch (this.wordRef())`; either form relays
the same payload. A method returning such an accessor's reference composes
the relay, and so do overloaded `*` and `->` operators that return it. A
method that keeps a payload, by binding it and storing it, or by passing the
field on to a function that does, is described by its store summary, and a
caller whose value holds a local owner's text is rejected where that text
would reach a global (`GTI-S2045`):

```gti
class Line {
public:
  Word word;
  Line(std::string_view text) : word(Word::text(text)) {}
  void passOut() { keepWord(this.word); }   // keepWord stores into a global
};

Line line = Line(input.view());
line.passOut();                             // GTI-S2045
Line("literal").passOut();                  // valid: ownerless
```

`std::optional<std::string_view>` and `expected<std::string_view, E>` are
ordinary classes of this shape, so a value over a local owner can test and
read its success view:

```gti
std::optional<std::string_view> maybe =
    std::optional<std::string_view>(input.view());
if (maybe) {
  std::println(*maybe);                    // a view of input
  std::string_view view = maybe.value();   // keeps input borrowed
}
kept = maybe.value();                      // GTI-S2045
maybe.value_or("none");                    // GTI-S2045: value_or binds by value
expected<std::string_view, int> parsed =
    expected<std::string_view, int>(input.view());
if (parsed.has_value()) {
  std::println(parsed.value());            // a view of input
}
```

An optional or expected over literal text is ownerless and may be returned or
stored. `std::move(maybe).value()` moves the field and binds its payload by
value. Extracting the payload does not extend the lifetime of its owner.

#### Conversions, field relays and returns

An implicit conversion is a construction whose argument and converted value
are the same expression. It keeps the argument's owner as an explicit
construction does. A view binding's owner, not the binding, is what the value
depends on:

```gti
std::optional<std::string_view> maybe = input.view();      // views input
expected<int, std::string_view> failed = unexpected(input.view());
std::string_view view = input.view();
Token token = Token(view, 1);                               // views input
```

A constructor that stores a text field of one of its class parameters,
directly or through a method that returns that field, relays it. The new
value holds the argument's text at the path the constructor stores it in. The
constructor must name the parameter once and have an empty body, like the
publishing constructors above. `expected`'s constructor from
`unexpected_value<E>` is one: it stores `std::move(failure).error()` in its
error alternative.

```gti
class Wrap {
public:
  Word word;
  Wrap(Token token) : word(Word::text(token.text)) {}
};

Wrap wrap = Wrap(token);              // wrap.word's payload views input
std::unexpected_value<std::string_view> failure = unexpected(input.view());
std::println(std::move(failure).error());          // a view of input
```

A function may return a value over the referent of one of its read-only
reference parameters, such as the text of a `std::string&`. Each call's
result then views that call's argument, as a value built over it locally
would:

```gti
expected<int, std::string_view> parse(std::string& input) {
  if (input.empty()) {
    return 0;
  }
  return unexpected(input.view());
}

mut std::string source{"bad input"};
expected<int, std::string_view> parsed = parse(source);
if (!parsed) {
  std::println(parsed.error());       // a view of source
}
source.append("!");                   // GTI-S2017 while parsed is used later
kept = parsed.error();                // GTI-S2045
```

Alternatives that hold no dynamic text, like `return 0;` or `std::nullopt`,
may sit beside the dependent return, and a function may return such a call
of its own parameter. When the result borrows storage owned by a parameter,
that owner must be one read-only reference parameter. A local, a by-value or
`mut` owner parameter, a second owner parameter, a method's receiver, and a
temporary argument are each `GTI-S2045`, as is an implicit conversion inside
a constructor initializer. A return that would need two implicit conversions
is not supported. A by-value `std::string_view` parameter already borrows
caller-owned storage. Returning it in an `std::optional<std::string_view>`
preserves that dependency. Returning the resulting optional past the owner's
lifetime is diagnosed as `GTI-S2017`.

#### Nested values

A value that holds a view may itself be stored in a field or payload of
another value. A constructor that stores a class parameter whole, as
`Report(Diag diag) : diag(diag) {}` does, nests the argument's text under
that field, and the same holds at any depth and for payloads, so
`std::optional<Token>` and `expected<int, Diag>` keep their owner's text:

```gti
class Report {
public:
  Diag diag;
  int code;
  Report(Diag diag, int code) : diag(diag), code(code) {}
};

Report report = Report(Diag(input.view(), 1), 2);
std::println(report.diag.text);              // a view of input
std::optional<Token> maybe = Token(input.view(), 3);
if (maybe) {
  std::println((*maybe).text);               // a view of input
}

expected<int, Diag> check(std::string& input) {
  if (input.empty()) {
    return 0;
  }
  return unexpected(Diag(input.view(), 3));  // the caller's input
}
```

The nested value is read through fields and through accessors returning a
reference to it, such as `*maybe`, `maybe.value()` and `result.error()`. It
cannot be copied out of its value (`Diag d = report.diag;` and `Token t =
*maybe;` are `GTI-S2045`), and storing its text is `GTI-S2045`. A function
taking an optional or expected of such a class by reference may read its
text and return a count from it. One that stores the text in a global
rejects a caller passing a local owner's text; copying the nested value out
is a representation limit (`GTI-S2045`).
Passing a value whose text sits in a class field, like `Report`, to a
function is `GTI-S2045` for now.

A reference that a call returns into such a value is that value's field, as
`value.field` is. A method such as `Word& wordRef() { return this.word; }`, or
a function such as `Word& pick(Line& line) { return line.word; }`, returns the
field of its receiver or argument, so a `switch` may observe the result in
place, directly or through a reference local bound to it:

```gti
Line line = Line(input.view());
switch (line.wordRef()) {
case Word::text(value): std::println(value); break;  // a view of input
case Word::none: break;
}
Word& word = line.wordRef();
switch (word) { ... }                    // also observed in place
keepWordRef(line.wordRef());             // GTI-S2045
Word copy = word;                        // GTI-S2045
```

The result, or a reference local bound to it, cannot be passed, copied or
moved out, stored or returned, so a function that stores the text cannot
keep it past its owner. A callee whose returns are not field paths of its
receiver or argument cannot be tracked, and such a call over a local owner's
text is `GTI-S2045`. Over literal text the same references may be passed and
stored.

A method whose returns name several fields of its receiver, such as
`Word& either(bool first) { if (first) { return this.word; } return
this.other; }`, returns any of them. A `switch` may observe its result in
place, which is then a dependent value through each field. Inside the class
or on a formal, a call of such a method reads every field it may return,
since a payload binding cannot name the field it came from. A function's text result, and what a callee keeps from a reference argument,
borrows everything that argument holds (L-OWN-02 phase 4).

An adapter that needs to retain dynamic input can instead declare a checked
`std::string_view&` or `c_string&` field and accept the same reference type in its
constructor. The adapter borrows the view object and retains its underlying
text dependency separately. Both must outlive its uses: neither invalidating the
text owner nor replacing the borrowed view is permitted while the adapter is
live. This does not enable by-value dynamic views in arbitrary aggregates, and
does not copy or allocate the input text. JSON's private scanning adapters use
this checked-reference form.

A view read through such a reference, as in `this.text`, is dynamic: it keeps
the external text owner. It may be inspected, indexed, copied into a local
(including through a relaying call from a reference formal),
passed to a parameter, or returned from a method under that method's receiver
dependency. A fresh adapter built over a local view borrows that exact view
object as a bound adapter does. The view cannot be passed to a constructor that
stores it by value, stored in a field, or escape the owner, including through a
relaying call.

An owning wrapper may relay a field's text accessor, for example
`return text.view();` or `return this.text.view();`. Both spellings retain
the same enclosing receiver dependency when `text` names an instance field.
A same-named parameter takes precedence; a shadowing local owner still cannot
escape, and static methods do not acquire an implicit receiver.
The summary names the enclosing receiver (or one
read-only reference parameter for a free relay); body analysis must validate
that the selected call actually returns a borrow from that source. Merely
calling a method on an owner does not prove this. Local owners, by-value owning
parameters, and fresh temporary owners cannot supply an escaping view.

Immutable local text aliases preserve the predeclared return dependency of
their initializer, including alias chains and nested lexical scopes. Resolved
body analysis still verifies the exact owner and rejects an escaping local
owner. Shadowing does not borrow a parameter's identity. Mutable text locals
are not inferred as return relays yet: they require a path-sensitive assignment
summary that proves one owner across every return path.

A relay may also return a string literal on another path, for example
`if (empty) { return ""; }` before returning an owner's view. A `c_string`
relay may similarly return `nullptr`. These lifetime-independent alternatives
need no escaping loan inside the function; the dynamic alternatives still
require the declared owner. Callers conservatively retain the summarized owner
dependency for the whole result, even when a literal/null branch executes.

A stored text value is independent only when its actual contents are proved
ownerless. Literal-only fields and arrays can yield independent views, but a
declared text type alone is not that proof. Owner-tracked fields and array
elements preserve their external dependencies when read, copied or returned.
A function selecting from an array parameter exposes that parameter as a
supplier; its callers retain the actual owners of the supplied elements.
Destroying the array's physical storage does not invalidate a direct copied
view when those external owners remain live.

A checked `std::string_view&` or `c_string&` also borrows the view's physical
storage. Its storage lifetime is separate from the lifetime of the characters
that the view designates. A shadowing local remains a local; its name cannot
substitute for a parameter's supplier identity.

The receiver path may include indexing, including an overloaded subscript:
`return records[index].text();` can relay the enclosing receiver's dependency
when resolved body analysis proves that the selected element and text accessor
retain that owner. A free relay through a read-only reference parameter follows
the same rule. Indexing alone does not establish a lifetime contract, and a
retained view still prevents conflicting mutation of the enclosing collection.

`std::string::c_string()` and `std::string::try_c_string()` use the same
single-owner dependency model for the compiler-owned `c_string` boundary type.
The unchecked spelling always returns the string's non-null terminated storage
and permits embedded NUL bytes; the checked spelling returns `nullptr` if an
embedded NUL is present. A retained result prevents mutation, movement, or
destruction of the source string and cannot escape a local owner. A `c_string`
received from native code has no inferred GTI owner, and hidden retention by a
native callee remains part of that API's external contract.

Both accessors use the general unsafe owner-witness bridge from
`std.memory` inside their safe, source-defined policy. The raw address carries
no checked lifetime by itself: the nominated string owner supplies the mandatory
read-only dependency. The compiler verifies that dependency and the exact staged
address inputs, but neither stores the prefix length nor scans for embedded NUL
bytes. These rules apply equally to unrelated user-defined character owners.
