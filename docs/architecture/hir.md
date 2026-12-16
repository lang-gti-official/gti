# Typed HIR

Status: Implemented concrete-instance, typed-value, normal-exit lifecycle, and
defined-failure identity foundation.

HIR is GTI's backend-independent graph of concrete program instances and
executable typed values. It sits after semantic analysis and before body-local
control-flow lowering. It is not a pretty AST and it is not an independent
type system.

Typed statement macros are expanded and ownership-checked by semantics before
HIR execution lowering. HIR consumes that retained statement expansion and
does not instantiate an eager runtime function for a `#macro` declaration.
The result consists of ordinary typed branches, calls, places and full
expressions; MIR owns their control flow, failure edges and cleanup. Changing
the source spelling from `[[deferred]]` to `#macro` introduces no second
executable representation or backend macro interpreter.

Value macros and void macros with local returns use `HirValueKind::ScopedResult`.
Its `regionBody` owns checked ordinary statements; each local return names that
value's exact `resultRegion` identity. Nested regions and fresh lambda bodies
have independent return domains. Structural verification rejects missing,
forged or cross-region return targets and recursive region edges. Results are
owned/dependency-free in this profile; borrowed result-origin joins are not
inferred from backend representation. MIR materializes a typed join result,
keeps it in failure cleanup during local destruction and then exposes its
transport value to the enclosing full expression. Void templates with no
local returns retain the statement-only path and need no result join.

Concrete function instances preserve the semantic owned-pointee accessor
summary (exact receiver-field identity and private borrow operation), refreshed
from concrete instance analysis. It is proof metadata, not a synthetic field
access: the accessor call and its returned loan still describe execution. In
particular, lowering must not replace a source accessor with a caller-side
access to that accessor's private storage.
Synthesized receiver operands, including witnesses for unsafe raw-reference
returns tied to `this`, retain the concrete body-domain receiver place key.
Debug availability and ordinary ownership analysis therefore consume the same
receiver identity as explicit source `this` expressions.

HIR values retain the complete no-normal-borrow-result proof through an immutable shared object when a call requires it. Range-for statements own their iteration plans the same way. Ordinary values and statements reserve only a handle for each optional record.

## Inputs And Outputs

Expression-valued assignments retain their complete written target in the AST
`PlaceSet` node. Semantics checks its ordinary mutable-place authority and
active result-loan conflicts. HIR `PlaceSet` retains the exact typed target
and right operand; an overloaded compound operation instead retains its
selected ordinary call. MIR evaluates the target dependencies once, then
assigns through that resolved place or returned loan using ordinary store,
failure, replacement-cleanup, and full-expression loan endpoints. The backend
does not infer writability from a native C++ call result or inline an accessor
into its private field.

`HirLowerer` in `include/gti/hir.h` consumes the checked `Program`, target, and
the immutable `SemanticModel` and narrow `SemanticInstanceProvider`. It
produces `HirProgram` plus diagnostics. Concrete generic validity is obtained
through semantic instance reanalysis; the lowerer does not receive the mutable
semantic-analyzer facade or create its own type/ownership rules.
Concrete class fields retain that analysis's exact binding type, traits and
selected initializer, including checked owned value-expression substitution and
nominal-field defaults. Open-primary lifecycle unavailability is not an explicit
source `= delete`: the concrete structural trait query determines copy/move
availability while preserving written policy. A declared default constructor
whose requirements fail for the application's arguments, such as
`box() requires std::default_initializable<T>` in `box<Tracked>`, is unavailable
on that application, because construction overload resolution never selects
it. Its concrete status is `Deleted`, while the open primary keeps `Declared`.
HIR does not ask a backend to evaluate generic arithmetic or synthesize missing
field initialization.
`HirProgram::instanceSymbols` retains the exact ordered semantic symbol records
introduced only by those concrete analyses. Their request-wide IDs are disjoint
from primary and other instance symbols. When a local initializer introduces
an owner-dependent text view, semantics records its refined traits on both
the binding and its own symbol, including in a selected generic branch.
An instance cannot change an inherited declaration. HIR checks concrete binding types and
access against these records; lowered-program construction copies them into the
ordinary symbol inventory. The backend never discovers missing locals from AST
or fabricates their types. Different substitutions and shadowed branch locals
retain independent source/type identities; discarded arms contribute no facts.
Generated default construction retains the already-admitted concrete owner's
discovery depth: its field schedule is not a second source-instantiation edge.
Each distinct generic constructor still consumes the request's instance budget;
ordinary constructor bodies and all other discovery limits remain unchanged.
Every reanalyzed body has its own analysis, including a range whose types do
not depend on generic parameters. Plan verification retains exact
non-dependent range types and selected protocol operations, and checks the
range's source bindings, element access and staging. `HirRangeIteration`
carries no loan ids: MIR lowering derives range and element loans from those
bindings, and the MIR verifier owns their access, parent and carrier checks.
Successfully checked static assertions are skipped entirely: they are semantic
obligations, not HIR declarations or executable values.

Exact enum identities named only by concrete function or constructor type
arguments are retained in complete lowering as well as the reachable prefix.
The identity walk finds nested enums without requesting unrelated class layouts
or executable bodies merely because their types occur as generic arguments.
An enum's actual payloads still discover the layouts they require. This keeps
the concrete catalog closed even for a constraint-only generic call whose
signature and body never create a value of its type argument.

### Reusing a scalar return across revisions

When two complete frontend requests share a `MirVerificationCache`, the
second can restore the body of a discovered free function with one scalar
return. Discovery, semantic lookup, parameter lowering and the decision to
omit a body still run. The supported expression tree contains only matching
`int` or `float` parameters, literals, grouping and built-in arithmetic.
These leaves have no outgoing demands. Calls, conversions, generic instances,
generated operands, cleanup, captures and loans take the normal path.

The frontend compares configuration and source ownership, declaration and
instance identity, expression shape, binding and value facts, ownership,
places and local failure outcomes. Parameter reads must resolve to the same
formal position. If adopting a preamble renumbers symbols, the frontend
translates the corresponding parameter roots in both representations. Dense binding, statement and value ranges
must still match. A hit binds the current syntax and place domain, restores
the source index and advances the same ID ranges. No syntax owner is retained.
An edit that moves a dense range can therefore cause a conservative miss.

### Reachable executable prefix

Concrete analysis must cover every declaration, because instance reanalysis
reports the diagnostics of generic bodies. Executable lowering needs only what
the program can run. With `FrontendOptions::lowerReachableOnly`, which artifact
builds set, `HirLowerer` first seeds only the program roots and drains the
worklist:

- the hosted entry;
- library exports;
- every C declaration and `[[c_abi]]` or `[[c_opaque]]` record, because the
  native header and layout checks publish the C boundary whether or not GTI
  uses it;
- non-generic enum identities;
- the concrete classes that template declarations name in signatures, fields,
  and bases, because templates are emitted whether or not they are
  instantiated.

Machine code holds only what the program reaches. A backend that says so
(`Backend::reachedCodeOnly`) gets `HirLoweringScope::executableRootsOnly`, which
seeds the hosted entry, the exports, the C functions with a body, and the C
functions that attach and detach a thread. A class of the standard library or of
a checked package then also has no separate copy of its field initializers.

It then seeds every other declaration exactly as complete lowering does, and
drains the worklist again. `HirLoweringScope::completeDeclarations` narrows
that second seeding to the given top-level declaration ranges. Artifact builds
(`FrontendOptions::lowerLibraryReachableOnly`) pass the entry unit and every
application or package unit, so a compiler-trusted prelude or standard-library
declaration is lowered only when the roots reach it. That pass never changes
the prefix. With reachable trusted-body analysis, selecting a function whose
primary body facts are absent records a `requiredSemanticBodies` request.
That partial result is invalid HIR and cannot reach MIR. The frontend checks
those primary bodies in a fresh semantic snapshot and repeats discovery.
Instance reanalysis still owns concrete generic facts; it does not substitute
for checking the primary definition or mutate its base snapshot.

Instances are appended to their tables when first enqueued, and are finished
once processed. Ordinary on-demand enqueueing discovers everything else the
roots use: callees, constructors, destructors, virtual members of reachable
classes, callback and thread-task adapters, and argument-append targets. So
the tables after the first drain are a closed prefix of the final program, and
a later instance is never referenced from them. Instance identities are table
positions, so truncating every table to the prefix keeps each identity. The
truncated tables are classes, functions, constructors, destructors, lambdas,
both adapter families, enums, and instance symbols.

`HirLoweringResult::reachable` carries that prefix only when it is smaller and
passes `verifyHirProgramPlans`; otherwise lowering uses the complete program.

HIR retains shared owners for synthetic statement roots it actually lowers.
A concrete semantic delta owns its selected macro expansions, but that delta
and the temporary `HirLowerer` may die before MIR uses HIR's raw source pointers.
`shareMacroExpansion` shares the selected root through the semantic query, and
`HirProgram` retains it once. Nested expansions retain their separate roots,
including queries inherited through a model delta; the query preserves the
ordinary synthetic-syntax stability observation. HIR copies and reachable
prefixes preserve those owners without retaining whole semantic analyses.
MIR records typed operations and source spans, not these AST pointers.

### Entry-unit scope

`HirLoweringScope::entryDeclarations`, set by the frontend from
`FrontendOptions::lowerEntryUnitOnly`, seeds the program roots above plus the
entry source unit's own top-level declaration range exactly as complete
seeding does, drains the worklist once, and seeds nothing else. The result
holds what the entry unit's code reaches and reports only those instances'
diagnostics. Editor snapshots use it so an open file's instance diagnostics
match `gti check` for that file's code while library instances nothing in
the file reaches are left to the library's own check. `gti check` and builds
never set this entry-only option; artifact builds use the separately described
trusted-library scope, while `check` retains complete lowering. The scope is a
seeding choice, not a semantic one: every lowered instance is lowered exactly as in complete
lowering.

### Library-only instance bodies

`HirLoweringScope::omitLibraryOnlyBodies`, set by the frontend when
`FrontendOptions::lowerLibraryOnlyInstanceBodies` is cleared, narrows what an
entry-unit scope lowers. An instance is library-only when its declaration
belongs to a compiler-trusted unit (`HirLoweringScope::trustedUnits`) and every
class and function argument names only classes and enums of trusted units,
with no lambda, function item, open parameter or symbolic value: the same
eligibility semantic analysis uses to reuse instance analyses across
snapshots. Such a function, constructor or destructor instance is processed
as usual up to its body: its concrete instance analysis still runs, its
diagnostics are reported and its signature facts are recorded, but no body is
lowered, so the callee, constructor and class instances only that body would
request are not discovered, and a non-generic library-only function needs no
primary body (no late demand). The instance is marked `bodyOmitted` and keeps
only its parameter bindings and signature facts (return borrow summaries,
published text relays, a constructor's complete borrow summary); a constructor
keeps no initializers. MIR lowers it as a signature-only declaration (see
[mir.md](mir.md)). `HirLoweringResult::omittedInstanceBodies`
counts the omissions and `FrontendWorkMetrics::hirOmittedInstanceBodies`
reports them. Class instances are never omitted: lowered bodies of the file's
own instances reference their layout.

A function instance whose concrete reanalysis reports an error is likewise
processed up to its body and then stops: its diagnostics are reported, but the
body is not lowered and the lowering is marked invalid. A failed expression
keeps no instance record, so lowering it would read the primary body's facts
through the instance delta and admit instances that still name this instance's
own generic parameters; their analyses would only repeat the failure.

The LSP clears the option because it never reads HIR bodies, only the
diagnostics of HIR and MIR. The frontend applies it to analysis through HIR
and through MIR alike; code generation needs every body and never clears it.
The contract follows from the scope rule above: an instance that
only a library-only body would request is, like one that only unreached
library code requests, the library's own `gti check` concern. `gti check` and
builds keep every body.
The frontend lowers the prefix to MIR. The lowered-program declaration
inventory then omits a non-generic class, function, or constructor that has no
instance. Generic declarations remain, because retained templates can name
them. Without the option, seeding and instance order are unchanged, so
inspection of every declaration's lowering keeps its established form.

The concrete discovery worklist retains the first outer requesting source span
alongside its existing depth bookkeeping. Missing-definition diagnostics from
semantic instance reanalysis use that requesting call as primary and preserve
the internal call, declaration, and distinct immediate request as related spans.
This is diagnostic provenance only: it changes neither instance keys nor
discovery limits, semantic selection, or executable HIR/MIR behavior.

An error inside a trusted library instance that user code first required is
re-anchored the same way. Its primary becomes the requesting site, and the
library location becomes a "Reported inside this library instance." note.
The worklist also retains the application call that crossed into a trusted
library. A failing library static assertion uses that call as primary and
retains the outer request as context. Other library errors preserve the outer
request as primary and show the distinct library call as context.
A named call requests its instance at the callee name. An overloaded operator
requests its instance at the operator token, such as the `=` of an assignment
that selects `operator=`, and a contextual conversion at its converted
operand, so their library-internal errors are re-anchored too. A warning,
such as a raw-pointer audit finding, describes the library's own code and
keeps its library location, so the audit's library-finding policy still
applies to it.
Several internal failures of one request can then share a primary. Reports
that differ only in their library locations merge into one diagnostic that
lists each location. Reports from different concrete instances keep their own
substitution and request notes, so they stay separate. Separately, the
frontend drops an exact repeat, such as one check run twice over the same
syntax.

For early constant requests, `lowerConstantFunction` and
`lowerConstantConstructor` reuse ordinary body lowering on a closure rooted in
one completed constexpr function, method, or constructor. Semantics supplies
the completed-definition inventory after primary body and scope analysis. A
fully selected body has also passed loan-flow validation. A generic primary
with deferred compile-time branches is available only for concrete reanalysis;
its incomplete primary flow is not a return, movement, or borrow proof. Every
discovered source callee must belong to that inventory; registration alone does
not authorize lowering. Concrete reanalysis must select every compile-time
branch and validate the resulting flow before HIR can publish its body.
A `constexpr for` statement lowers to the same `CompileTimeBranch` as a
selected `if constexpr` branch: one block per expanded element, taken from the
semantic expansion record, and nothing for the sequence expression. A deferred
expansion in a symbolic primary invalidates lowering like a deferred branch.
A reflected field access (`field.get(owner)`) lowers as the field projection
semantics aliased it to; the call's source is registered as a source alias of
that value so statement-level lookups by source still resolve.
The root carries exact semantic owner/function/constructor type/value
substitutions; ordinary instance
discovery and semantic reanalysis validate concrete generic bodies and callees.
The staged closure admits passive structural class catalogs with ordinary exact
field substitution. Its instance provider forwards semantic concrete enum
descriptions, so generic enum rows in the closure carry the same substituted
alternatives as whole-program lowering. Discovered constexpr methods and constructors must likewise
belong to the semantic completed-definition inventories. Constructor rows retain
semantic constexpr eligibility explicitly; a generated native constructor does
not establish it. The constant executor currently admits read-only methods and
explicit constructor field initialization. Staging still excludes destructor
execution, active cleanup, bases, polymorphism, compiler-capability owners, and
generic packs.
It produces no program-initialization or hosted-entry plan and deliberately
omits the whole-program seal's active-statement inventory. It retains the
semantic program snapshot so declaration witnesses, including tracked intrinsic
contracts, remain bound to the exact analysis during staged MIR verification.
Its output can feed the
ordinary failure-metadata builder and MIR lowerer, but cannot pass normal
whole-program plan verification or be published to the backend. Normal
`lower` retains its original seal and program-plan checks.

`HirProgram` owns:

- the selected execution profile copied from the pre-semantics target facts;
- the semantic analysis seal, artifact program kind, exact
  program-initialization plan, hosted-entry or dormant embedding-export plan,
  and merged module initialization body;
- concrete class, function, constructor, destructor, and lambda instances;
- exact native callback adapter identities linking a callback type to one
  concrete free-function instance;
- exact managed-thread task adapter identities linking one concrete spawn
  value to its task type, exact `void` or owned result type, and once-invocation
  contract;
- enums and resolved class/base/lifecycle metadata;
- executable `HirBody` values, bindings, statements, and root statements;
- snapshot-local full-expression identities plus typed lexical/value drop
  obligations for values that require structural cleanup;
- source-expression to concrete-value mappings used by optimization analysis
  and cross-phase verification.

IDs are stable only inside one `HirProgram`; zero means no identity.

Enum discovery keys each row by its complete semantic type: primary enum
identity plus canonical type/value arguments. Semantic substitution supplies
the exact alternative signatures and folded lifecycle facts. Generic primaries
are not concrete representation rows. Discovery publishes a concrete enum row
before visiting its payloads, then recursively discovers every alternative's
concrete class/enum dependencies, including alternatives never constructed in
source. This permits finite recursive owning sums without inventing a second
generic type system or omitting an unused alternative from layout.

Namespace and member type aliases discover exact enum identities separately
from class layouts.
Walking an alias's type arguments may register enum rows, but a class appearing
only in that metadata retains a forward identity rather than an executable
class instance. An enum's actual alternative fields still discover the class
layouts their representation requires. Semantic alias validation is unchanged;
validating a type is not authority to instantiate its construction or cleanup.
A function or constructor instance's type arguments follow the same rule when
they name a type only as instance identity, such as `tag<Metadata<int>>()`:
complete lowering and staged constant closures register their exact enum rows
without class layouts, because declarations seed only non-generic enums and a
constant closure seeds no declarations. A reachable prefix additionally seeds
the concrete classes that an instance's type arguments and signature name.

Class instances retain an ordered type-alias catalog pairing the primary
semantic `TypeAliasId` with the exact owner-substituted type. Semantic instance
analysis resolves aliases, including checked value-generic expressions and
exact nominal specializations; HIR verifies the declaration order and closed
types against the primary semantic catalog. MIR preserves these rows without
source pointers. Detached lowering checks them independently against the
resolved declaration inventory. Retaining this catalog does not itself enqueue
class layouts; executable fields, calls and signatures discover the concrete
instances they need. The C++ representation planner can therefore publish
ordinary concrete classes containing aliases without substituting a
representative instantiation's field type or construction operation into a
source template.

A value's ordered `sequencedInputs` complete before the value itself; a comma
alias sequences its left operand this way. These are structural evaluation
dependencies whose results are discarded. They share the full-expression
lifetime; verification rejects missing, duplicate, cyclic, nonreturning, or
cross-expression dependencies. Reachability, lifecycle assignment, and
synthetic-default checks include these graph edges. MIR schedules the existing
call and construction operations.

Prefix `?` through `std::tryable`
([ADR 029](../decisions/029-tryable-propagation.md)) lowers to a
`Propagation` value with a `HirPropagationPlan`. The plan has five steps:
- the operand;
- an ordinary static call of the block's `has_value`, borrowing it;
- `take_value` and `take_residual` calls, each consuming it on its own path;
- the residual return: an implicit construction of the return type, a selected
  `std::from<Return, Residual>::from` call, or the residual itself.

A temporary operand is borrowed in place and moved into the consuming call.
An explicit `std::move(place)` leaves the place in place: the test borrows it,
and each consuming call receives its own move of it. A named operand is
borrowed and copied. HIR verification checks:
- each call against the semantic record's block function and its argument
  kind;
- that every step belongs to the propagation's full expression;
- the residual construction or conversion's selected identity, argument and type.

In an async instance the plan also carries `exitWaits`, one wait for each
task the exit cancels and awaits (RFC 0015, slice 3). Semantic analysis
selects the waited bindings: locals and by-value parameters of the function
whose task type has no open parameters and whose move state is definitely
available at the `?`, latest declared first, each with the task's
`await_cancel`, `await_suspend` and `await_resume` calls. It records an
explicit move of each binding so MIR keeps its drop flag. `exitWaits` lists
every cancel call (a read borrow of the binding, result discarded) and then
every await (an ordinary `HirAwaitPlan` that moves the binding). The waits
are source-less, are not operands of the propagation, and each is the sole
root of its own full expression in the propagation's statement, so each ends
its own loans and temporaries. HIR verification checks their count, order,
selected calls, binding places and full expressions. A later wait source,
such as a task group, adds entries in the same order rather than a second
mechanism.

Semantic analysis selects the direct path before consulting `std::from`, checks
the selected conformance's constraints, and records its ordinary call and complete
return dependency contract. HIR retains that call in `residualReturn`; MIR's
existing failure branch schedules it with ordinary call effects and cleanup.
No new MIR operation, backend intrinsic, or wrapper-specific conversion is used.

`expect(message)` uses the same selected-combinator record and eager input
contract, with receiver then counted message rather than a mapper. Its success
arm extracts/moves the active owned value, borrows the reference success, or
performs the void observer; its
error arm is the same terminal `Panic` intrinsic used by the trusted panic
declaration. The intrinsic carries the call's semantic failure origin and
caller-tracking contract. HIR plan checks reject a normal continuation or a
different message on that arm. MIR conditional lowering joins only normally
completing branches; the panic arm cannot initialize a result slot or add a
fictional success value. Existing cleanup obligations own receiver/error and
message-storage cleanup after the panic record has been captured.

Each concrete source constructor selects its omitted declaration field defaults
into its own HIR body. Explicit initializers override defaults; the combined schedule remains
base-first and field-declaration-ordered. Each selected initializer has a distinct
full-expression before constructor body statements. The declaration initializer
catalog remains available, but is not a second execution site for these owners.
Generated defaults with declaration-initialized fields also receive a concrete,
source-free constructor instance. Its zero declaration identity is not a
fabricated AST constructor: semantics selects the declaration defaults through
`ClassLifecycleInfo::generatedDefaultFieldInitializers`, HIR lowers their exact
concrete expressions in field order, and MIR owns publication, failure edges and
rollback. Verification checks each selected expression against the original
field declaration and rejects missing, reordered or substituted defaults. This
does not add implicit initialization for fields without a declaration default.
Its body has no statement roots, but selected initializer values may own scoped
result regions. Verification starts the result/return graph at those values and
requires every body value, nested statement, and local binding to be reachable
from the selected initializer schedule; unrelated body inventory is rejected.
Selected defaults retain existing scalar initialization conversions through one
semantic compatibility rule; literal-dependent narrowing is still selected in
semantics, never reevaluated by an IR verifier.
The generated identity survives in MIR and is checked against the detached
constructor catalog, so a backend cannot infer or erase it from parameter arity.
Concrete class rows independently retain the semantic obligation to use a
generated schedule, even when no default construction of that specialization
is selected. Removing a constructor row and its call target therefore cannot
turn the operation into native default construction. Unused defaults need not
be instantiated merely to prove that obligation. Detached declaration metadata
and optimization replay retain the same immutable fact.
Final-address object construction and prefix emplacement propagate the same
selected generated constructor failure while preserving their own preflight
checks and publication rules.

Selected initializer source values retain their resolved expression types;
the field target type need not be identical when semantic initialization
permits a conversion. HIR checks the existing context-free scalar or null
conversion rather than retagging the source value. Literal-dependent range
decisions remain in semantic contextual typing.

Generated base and field construction share one semantic schedule obligation,
`ClassLifecycleInfo::generatedDefaultInitializers`. A fieldless derived owner
still selects this schedule when it has a state-bearing base: that base may
itself have a generated constructor and owning declaration defaults. HIR
discovers each exact concrete base, including generic and multilevel chains,
and records a source-free `generatedDefault` constructor with zero declaration
identity. It does not fabricate an AST constructor or infer native defaultability.
Verification binds the base identity, selected target/generated status, and
ordered field initializers to semantics. A required base schedule cannot lose
its constructor target. This subsumes the older nongeneric base-only selection;
empty owners without a state-bearing base or fields retain their existing route.
The backend emits no duplicate native in-class initializer for a field owned by
the selected constructor schedule.

Struct designated construction is resolved in semantics to a compiler-owned,
full-field construction declaration that is not a source-callable overload.
Its transfers use the same ownership analysis as explicit moves, by retained
compiler-generated expression identity rather than a public spelling match.
HIR receives declaration-ordered, exactly typed inputs; omitted generic field
defaults are concretely reanalyzed in their declaring class context.
`HirCallPlan::designatedOrder` is a verified permutation of parameter indices
in evaluation order, empty for identity. MIR uses this order when staging
inputs and rolling back, retaining declaration order for `Construct` operands.

Contextual collection lists retain a `ResolvedCollectionInfo`: the exact
collection/element types and the selected `collection_init` and
`collection_insert` declaration identities. Semantics validates this public
owned-value protocol without recognizing any standard-library class by name.
HIR builds a chain of ordinary static calls with ordered ownership inputs,
starting with the written count and then transferring the accumulated owner
and each next element. These values share the original list's source anchor
and full-expression lifetime. Existing MIR call staging, effects, failure
edges, transfer, and cleanup own execution; the backend never interprets raw
collection braces. Program-initialization effect analysis also records the
selected protocol calls and conservatively rejects unclosed generic effects.
Even cleanup-free intermediate collections get concrete temporary lifetimes
so a protocol call must publish successfully before the next element starts.

A concrete by-value parameter pack retains one binding but a distinct
`HirDropObligation` for each lexical-drop element. Each obligation records the
binding, concrete pack index, exact element drop type, and source-order
construction ordinal; it begins active at body entry. Trivial elements have
no drop row. MIR consumes these element identities rather than relying on
native parameter destruction for unused or partially forwarded packs.
Read-only reference pack elements retain their exact reference type and a
`ReadBorrow` expansion role. They have no element ownership or drop obligation;
MIR projects their existing parameter carrier and stages that borrow at the
selected call. A reference element cannot acquire a copy/move role from the
referent's traits.
Borrowed class elements may retain a copy/move expansion role only with their
exact semantic stored entry loan. HIR preserves the selected element's complete
reference-field dependencies; ownership of the carrier shell does not grant
ownership or mutable access to its referents. MIR retains the same element
identity across preparation, invocation and cleanup.
Concrete function-instance signatures flatten pack elements in order, including
zero elements, whether discovered through a scalar call, forwarded pack, or
virtual declaration. This does not flatten the body's source bindings: a named
pack still owns one grouped binding and its per-element cleanup rows. Thus a
virtual root and override share the same concrete signature without depending
on which call first caused either instance to be discovered.

Each closed payload enum carries a pointer-free lifecycle table in HIR: exact
ordered variants, exact field types, a per-field active-cleanup bit, folded
semantic traits, and the enum-wide active-cleanup bit. Payload construction
values still name only semantic enum/variant identity and ordered operands;
the table is the phase-owned proof used to decide whether those operands and
the produced enum value require transfer/drop obligations. HIR never derives
that policy from a backend representation or alternative name.

A switch that semantics recorded as consuming its subject carries one hidden
subject binding (`HirBinding::switchSubject`) in the statement's `binding`,
lowered before any arm binding. It owns the enum from the end of the subject's
full expression to the selected arm's entry, and its ordinary `Binding` drop
obligation follows the enum's folded traits, exactly like a local declared
before the switch. Payload extractions of that switch remain typed values of
the selected field; the statement's subject binding, not a separate HIR
operation, tells MIR that they take their fields by move. HIR lowering rejects
a pattern whose `consuming` fact disagrees with its switch.

For the admitted direct by-value callable family, HIR uses the ordinary
ordered-input schedule rather than a payload-specific call node. A direct
active enum selects `CopyValue` only when its folded traits permit copying and
otherwise requires an explicit or fresh move path. Results retain the exact
enum type and ordinary callable identity. An admitted ordinary class or struct
field retains that enum type in its existing initializer and lifecycle rows;
the containing class's folded move/drop policy is the transport authority, not
a new payload-specific HIR operation. Concrete generic owners and ordinary
storage-backed wrappers preserve the same exact fields, ordered inputs, and
drop descriptors; a generic type argument alone is not a stored field.
This keeps callable selection, containment eligibility, and
copy/move policy in the frontend while leaving concrete field publication and
result lifetimes to MIR.

The execution profile is immutable program metadata, not a body operation.
HIR preserves it for later concurrency boundaries but does not repeat the
global/static validity check owned by semantics or infer runtime capabilities.

## Foreign Storage

`ForeignStorageInfo` is the semantic declaration inventory for externally
owned C objects: exact source symbol identity, resolved ABI type, access and
external link name. HIR copies this inventory without synthesizing a module
binding, initializer or drop obligation. Source locations remain attached to
the resolved declaration symbol; target facts are retained by its type and the
analyzed-program target. HIR verification compares the inventory to semantics.

MIR preserves the inventory and explicitly marks symbol-rooted foreign places.
Program verification checks place identity, access and type against that table,
rejects GTI startup/drop/checked-loan obligations, and requires unknown-memory
effects on access. Optimization must retain the inventory unchanged. Lowered
storage rows carry the external symbol, and canonical serialization includes
these facts so declaration-only changes invalidate fingerprints. The C++
backend emits private C-linkage declarations bound to the exact native symbol;
the native bridge header declares the same object with object-level constness.

## Program Initialization And Hosted Entry

HIR copies the semantic `ProgramInitializationPlan` into one
`HirProgramInitializationPlan`; it does not reconstruct order from discovered
instances or module-body iteration. Each namespace global and non-generic
static field has one exact binding in the merged module body. `DataOnly` steps
have no module statement, value, or executable initializer root. `Initializer`
steps have one exact statement/root and must retain the nonzero source-backed
initializer value plus its source plan identity. A scoped result inside that
value contributes its transitively reachable statements, values, and local
bindings, not another module root or program-storage step. Inventory verification
follows these value-to-statement region edges as well as ordinary expression and
statement edges; unreachable extras remain invalid. Ordinary static fields of
generic classes are rejected by current semantics and have no accepted
program-wide initialization contract; excluding them from this plan is not
evidence of usable per-instance static storage.

Each process root with semantic native-retirement authority retains an exact
`nativeRetirement` cleanup recipe. It is not a lexical drop and cannot be
inferred from a backend representation. HIR verifies recipe presence, concrete
type and active-cleanup authority against the semantic initialization step;
MIR independently verifies the fully instantiated native-only recipe.

Thread-local declarations instead retain the semantic
`threadLocalInitializationPlan` as a separate exact `HirThreadLocalStorage`
inventory. Each declaration owns a typed initializer body and per-thread cleanup
recipe; it is never lifted into eager `Module/0` initialization or an automatic
lexical drop. HIR verifies the source declaration, storage identity and
initializer facts against semantics, including function-local declaration
identity. Evaluated uses preserve first-use requirements for MIR rather than
asking the backend to discover them from generated variable names.

An exact frontend-computed program constant becomes a
`programConstantSubstitution` value carrying the same `ConstantValue`,
`ExpressionInfo`, source expression, and type. This is the downstream proof
that a later data-only storage declaration need not be loaded early; the flag
cannot be inferred from the binding's constant metadata. Every other reachable
module value remains an ordinary storage or executable value.

`HirLowerer` independently recaptures the supplied Program/target identity,
matches the semantic analysis seal before seeding instances, and runs
`verifyHirProgramPlans` before exposing a valid result. The verifier exact-
compares the semantic and HIR seals, initialization and hosted-entry plans,
module binding/statement/value inventories, full representation-relevant
binding metadata, initializer provenance, and constant-substitution facts.

For a library request, `HirEmbeddingPlan` maps every selected semantic
`FunctionId` to its one concrete non-generic free-function instance and copies
the canonical symbol, qualified name, signature, ABI version, and request
span. That instance is the future wrapper root; ordinary declaration seeding
may still retain other source functions for the current whole-program model,
but they do not become public exports. Plan verification exact-compares the
semantic row and concrete instance, requires strict public-symbol order, and
rejects a hosted entry or native callback adapter in a library snapshot.

For an owned-argument entry, `HirHostedProgramEntryPlan` maps the exact semantic
entry, append function, vector constructor, and string constructor to concrete
HIR instance identities. It also copies the `main` anchor and exactly two
adapter-local failure operations. Owner generic arguments remain in the
constructed type/class instance, not in constructor-local argument lists.
Hosted construction and an ordinary source call of the same constructor thus
share one concrete identity. HIR and MIR plan verification reject spurious
constructor-local arguments on the selected hosted constructors.
The two adapter-local failure operations are native negative-count validation
and checked GTI count conversion. Allocation failure remains owned and sited by the exact
constructor or append callee; `allocation_failure/hosted_arguments` is reserved
and currently unproduced. This HIR plan is immutable data. The implemented
`MirLowerer::lowerHostedStartup` in `mir_hosted_startup_builder.cpp` consumes it
to produce the executable startup body and operation plan, ordered around
program initialization and final parameter transfer. Callee failures retain
their sites; infallible exhaustion uses the aborting path, not caller cleanup.

## Instance Discovery

Lowering seeds non-generic declarations and then drains growing worklists.
Processing a field, call, operator, constructor, destructor, lambda, return, or
parameter type can discover another concrete instance. A fixed pass over the
initial declarations is therefore incorrect.

Canonical discovery is bounded to 64 new-instance levels along one request
chain and, by default, 32,768 distinct generic class/function/constructor/destructor instances per
HIR request (ordinary or staged constant closure). The semantic instance
provider supplies the effective `generic-instances` limit, including during
edited-body analysis. Reusing an exact instance
does not consume another discovery level. The bounds are deterministic compiler
resource limits, not a proof that polymorphic recursion terminates: a runtime
condition does not stop concrete body discovery. Exceeding a bound reports
`GTI-S2105` at the requesting source, relates the declaration, and stops the
worklist before reanalyzing deeper bodies. The inventory includes generic-owner
members and empty-pack generic declarations; ordinary declaration roots do not
consume it. Ancestry remains intact when generic discovery reaches a new
nongeneric instance, rather than resetting at a bridge. Ordered depth/provenance bookkeeping
belongs to discovery, never to instance identity or backend representation.

Declaration seeding also closes over nondependent type components in generic
function and constructor signatures, fields, and bases. A concrete return such
as `pair<size_t, bool>` needs a class-instance identity even if its generic
owner is never instantiated: retained declarations still refer to that type.
Dependent components remain symbolic, and signature discovery does not enqueue
the unused generic owner or its executable method bodies.

Before a class type enters the worklist, lowering asks the semantic model for
its exact-specialization identity recursively. A matching primary application
therefore enqueues the specialization's distinct `ClassId`; a nonmatching
application enqueues the primary plus its concrete arguments. Resolution
builds a complete canonical key only for a class whose primary has a recorded
specialization. Reusing an existing class instance does not rediscover its
arguments, which were discovered when the instance was created; discovery is
monotone. Only a first instantiation site still propagates to them. Both rules
keep a deeply nested generic, such as polymorphic recursion through `Box<T>`,
proportional to its size rather than its depth squared. Before them, the
`a06` reproducer took about 20 seconds to reach `GTI-S2105`; it now takes
under one. HIR does not
compare specialization syntax, rank candidates, or defer selection to C++.
Each canonical generic class instance also retains the first source span that
requested it. That span is diagnostic provenance for concrete semantic
reanalysis, not part of instance identity or backend representation.

Generic declaration defaults are exhausted before an instance reaches HIR.
The worklist therefore sees the same complete ordered type/value identity
whether an argument was written, inferred, or filled from a default. HIR does
not store default syntax, evaluate dependent arithmetic, or ask a native
template to complete an instance.

A signature-pattern primary retains its public signature arguments in class
instance identity. Semantics publishes the resolved path from each extracted
type/pack parameter to that argument; HIR uses these projections for ordinary
field, constructor, and method substitutions. It does not repeat pattern
matching or flatten the public signature into a different class identity.

`HirInstanceIndex` (`include/gti/hir_instance_index.h`, compiled in
`src/compiler/hir.cpp`) answers "has this instance already been discovered?"
in constant time. It is a lookup structure only: the ordered instance vectors
in `HirProgram` assign identity and are the sole thing iterated, so instance
numbering and emitted output do not depend on it.

Concrete class instances retain substituted bases, fields, kind,
abstract/polymorphic state, transfer/share facts and nominal policies, virtual
roots, and structured base/field initializers. Function instances retain exact
linkage, external symbol where applicable, resolved dispatch identities, and
callable/borrow summaries. A global borrow summary carries its symbol root and
projection path in `BorrowOriginPlace`; call values copy the same metadata and
qualify the corresponding `PlaceKey` into their concrete body domain. HIR does
not infer this place from the callee body. Each `HirLambda` retains its exact
concrete semantic type, including the lexical declaration, physical
signature/captures, and enclosing generic identity. Function-instance indexing
and callable-target selection compare this full type; matching only a lexical
lambda ID or closure
shape would merge distinct generic bodies. Capture records retain the source
and environment-binding symbols, copy/move mode, type, traits, and initializer.
Each closure-producing `HirValue` carries its initializer operands in written
left-to-right order; an owned capture is an ordinary HIR `Move` with the same
place/ownership event used elsewhere. Ordinary by-value closure arguments use
the same ordered prepared-parameter schedule as class arguments: copying a
copyable local or field creates a fresh owned stage, while moving retains the
exact source ownership event. This applies to ordinary calls as well as packs;
the stage, rather than an untracked backend copy, owns argument cleanup.
Eligible read-only overloaded operators and ordinary immediate methods on a
semantically admitted borrowed carrier use
`ReadTemporaryBorrow` or `MutableTemporaryBorrow`. HIR preserves the selected
producer, its complete stored dependency set and access, exact call target,
receiver mode, and full-expression lifetime; MIR establishes the distinct physical shell loan.
Already-supported read-only operator observations outside that contract retain
their ordered `Value` receiver input. HIR gives that source carrier an explicit
full-expression lifetime slot while retaining its existing dependency loan;
the receiver stage is only an identity, not a copy or ownership transfer. It
does not itself grant a temporary receiver borrow or permit mutable access
that semantics rejected.
Callable parameters and call values
use an explicit boundary enum rather than a generic "non-escaping" boolean. The
`Confined` boundary retains invocation/forwarding requirements. A confined
parameter may additionally retain one exact same-type return transport when
all signatures are repeatable and the body returns only the exact moved
parameter. The bounded `Owned` boundary retains either an exact same-type
generic return or an exact generic owner/field destination, after semantics has
required an explicit source move. Concrete lowering substitutes the exact
callable and destination types, drops inapplicable symbolic contracts, and
retains constructor parameter-to-field move evidence. Confined
signatures retain exact `void`, `bool`, or context-supplied non-reference value
results without tracked borrowed state or lambda identity after concrete
generic substitution. Every signature carries its required read/mut/once
invocation capability and the concrete selected lambda or class-operator
capability. Callable call values carry the selected capability independently
from their confined boundary. Callable parameter records are canonicalized by
parameter index before crossing into MIR. Forwarding summaries are relations
between a source parameter and a concrete target parameter, so branch-local
source call sites that resolve to the same relation are collapsed after
semantic move-state analysis has proved their mutual exclusivity. `Once`
requirements reach HIR only after direct invocation or transitive forwarding
has an explicit ownership move; a selected trailing-`&&` call operator remains
distinct from reusable read and mutable targets. A
program-entry function additionally retains its semantic entry kind. The
owned-argument form turns the exact resolved source-defined append
`FunctionId` into a concrete `HirFunctionInstanceId` for the canonical
vector/string specialization; HIR does not rediscover that operation from
`std::vector` or method spelling. This target is a program-root reachability
edge even though the user `main` body contains no source call to it.

A concrete `[[c_abi]]` class instance additionally retains its semantic record
marker and ordered field-layout facts. HIR does not recompute padding, consult
LLVM, or infer C ABI eligibility from the emitted C++ representation.

An exact contextual conversion from a GTI function to a named native callback
becomes `HirValueKind::NativeCallback` plus one interned
`HirNativeCallbackAdapter`. The adapter contains only the concrete function
instance and complete `SemanticType`; it contains no C++ name, calling-
convention spelling, or executable thunk body. `verifyHirProgramPlans`
exact-checks the source conversion, function declaration/instance, ownership,
linkage, parameters, result, and every value-to-adapter reference. This makes
callback reachability a concrete-instance edge rather than a backend lookup by
function spelling.

Explicit `threadConfinedCallback` function facts come from semantic declaration
contracts. In the concurrent profile they select the adapter's `ThreadConfined`
entry policy before HIR; HIR verifies the target fact against the semantic
declaration and the conversion against the exact adapter. Signature-derived
registered worker/once policies remain distinct when no contract is present.

Native value invocation is a separate `HirValueKind::Call` family. Semantics
records `ResolvedCallInfo::nativeCalleeType` and any enclosing generic callable
boundary; HIR preserves that exact signature without manufacturing a selected
GTI declaration or adapter target. Its receiver is the callee value, staged as
a passive value before the ordered arguments, and its invocation capability is
read-only. HIR plan verification checks the signature, result, parameters,
receiver, lexical foreign-pointer unsafe effect, and absence of unrelated
static/lambda/adapter targets. Concrete generic callable signatures may select
the exact native type as an alternative to a function or lambda target.

A selected GTI-only namespace function becomes
`HirValueKind::FunctionItem`. Its `SemanticType::FunctionItem` contains the
nominal declaration ID and exact signature, while `functionTarget` names the
one concrete `HirFunctionInstanceId`. It has no operands, capture environment,
native adapter, or backend address. HIR plan verification requires the target
to be the same body-bearing, GTI-linkage, owner-free namespace function and
exact-compares result and parameter types. This preserves declaration-order-
independent semantic selection without making an overload set available to
later phases.
Unambiguous names use the same record outside contextual calls. Their zero-state
values can be ordinary bindings, captures, fields and value-pack elements.
Calling a function-valued field does not make the containing object a method
receiver: the callee operand retains evaluation while the selected namespace
target remains receiver-free.

An exact trusted thread-spawn call creates one `HirThreadTaskAdapter`. Its
identity retains the concrete task type, the exact spawning `HirValueId`, and
the required outer `Once` invocation capability. It also retains exactly one
concrete `HirFunctionInstanceId` or `HirLambdaId` task entry plus the selected
read, mutable, or consuming receiver capability. A function-item task uses its
already selected namespace function instance. The spawn value simultaneously
retains the ordinary owned callable transport and
`SynchronizationOperationKind::ThreadSpawn`; explicit and automatic join
values retain `ThreadJoin`. Program verification requires every adapter to be
nonzero, type-complete, referenced by its exact spawn, rooted in that exact
function/lambda instance and owner type, and ordered deterministically. HIR
does not erase the task, invent a native entry point, reopen `operator()`
selection, or recognize the source-defined `std::thread` wrapper.

The scoped-invocation path retains one ordered adapter list on its
`ThreadScope` value. Each adapter identifies that call, its exact task operand,
selected callable instance/capability and body-qualified semantic dependency
places. The `scoped` discriminator prevents reusing those adapters at an
ordinary owned spawn. HIR verification checks group/operand/type identity,
unique adapter roots, exact zero-argument `void` entries and dependency domains.
`ThreadScope` is a distinct synchronization identity with conservative memory,
user-code, failure and loan effects. MIR lowers this to one combined spawn/join
contract, including the exact entry dependencies of forwarded pack elements.
The backend consumes the verified MIR group, not these HIR records alone.

## Executable Values

A semantic-selected ordinary generated default with no initializer schedule
uses `DirectInitializer`, including the `Type()` expression spelling. Its
exact concrete class retains generated default policy, zero runtime inputs and
no constructor instance. Plan verification checks that semantic selection;
an unexplained `Call` result type cannot establish construction authority.
Scheduled generated defaults and declared constructors retain their exact
constructor targets. MIR consumes the existing construction path for each.
Generic construction verification substitutes declaration-bound arguments from
the exact enclosing concrete class/function/constructor instance through the
shared semantic substitution kernel, including exact specializations. A lambda
uses its exact lexical creator and must have one compatible context; missing,
conflicting or cyclic creator contexts cannot establish construction authority.
No argument is inferred from the construction result type.
Construction-plan verification indexes the body's values by ID and its
non-executing aliases by source for the duration of that read-only pass.
Indexes preserve first-match behavior for malformed duplicate IDs/sources;
they accelerate lookup without replacing producer, uniqueness, sequencing or
construction-provenance checks, and never survive a body edit.

An unsafe expression is the same grouping value after frontend permission
checking. Exact unsafe operations on its operand retain their ordinary
semantic/HIR/MIR markers and verifier requirements. Class fresh-result
aliases and callable environment identity therefore follow the rules below;
the unsafe wrapper creates no additional object, drop obligation, runtime
instruction or backend-specific lowering path.

Same-type fresh-result construction, and grouping or a builtin comma whose
value is a class object, are non-executing source aliases. A comma
denotes its right operand; its left operand becomes the first of the
producer's ordered `sequencedInputs`, so it completes, with its result
discarded and its temporaries kept for the full expression, before the
producer begins. `HirDirectInitialization` retains each wrapper's source,
immediate producer, exact concrete type and shared `HirValueId`. A construction
also retains immutable provenance issued by its selected concrete semantic
model, binding the source, immediate producer, exact type, and program snapshot;
grouping and comma have no construction proof, and verification requires a
comma's producer to sequence exactly its left operand. A class-instance ID alone is not evidence
that an expression denotes construction. Lowering returns
the producer's existing value rather than adding an Identity/Construct value
and competing drop obligation. Full-expression roots, initialization plans and
range plans resolve these aliases with `HirBody::valueForSource`; the public
source-value index also retains every wrapper. When the producer is a
checked expression alias such as a procedural macro invocation, the body
must map that non-executing source to the same value ID that the program
indexes for both the invocation and the executable expansion. This also
covers expansions that contain their own grouping. HIR verification rejects a
missing/retyped producer, a forged selected-construction decision, a transfer
disguised as fresh construction, and a mismatched shared value identity. An
ordinary/lambda/deferred invocation or executable outer value cannot be erased
by adding an alias, even when its result and argument have the same class type.
This includes nominal call operators and dependent branches whose primary model
has no selected-call record: concrete construction provenance remains required.
Grouping an explicit move stays transparent without making that move fresh.
A parenthesized lambda whose type, category, access and traits equal its
operand's creates no second closure either. Lowering returns the operand's
value and records the wrapper in `HirBody::sourceAliases`, so a binding,
argument, copy or immediate call of `(lambda)` consumes the producer's own
closure value, as lambda-call callees already did.

MIR consequently receives the same actual producer and initialization/loan/drop
schedule as the unwrapped expression. It verifies those executable operations
and failure/publication edges normally. There is no new backend elision choice
or source-only executable path. The constexpr compatibility adapter likewise
forwards to the existing producer evaluator; staged MIR erases the wrapper
before execution, rather than implementing another constructor rule.

HIR bodies retain source operand vectors and attach semantic type/category,
access, ownership, selected call/operator/constructor, intrinsic,
synchronization, dispatch, unsafe, move, and borrow facts to explicit values
and statements. A synchronization record names a thread spawn/join, atomic
load/store/read-modify-write/compare-exchange, or mutex lock/unlock operation.
Atomic records additionally retain the selected success/general order and,
for compare-exchange, failure order. The record is backend independent and is
attached only after semantics resolves a trusted private capability; HIR does
not infer it from `std` wrapper names or ordinary call spelling. Generated
range operations and constructor initialization use the same resolved call
records as ordinary source.

Read-only reference range bindings retain an explicit `elementOwner` statement
and binding in `HirRangeIteration`, together with the original dereference
value. Semantics chooses a checked alias for reference yields or independent
owned per-iteration storage for eligible value yields; `materializesElementValue`
preserves that choice. Verification checks the synthetic AST identity, exact
source producer, concrete type/category/ownership, and that the written
element reads that binding; the element's loan is a MIR fact. Generic symbolic range facts do not decide a concrete
yield's storage policy. Mutable-reference and ordinary by-value loop bindings
keep their direct paths. HIR does not create temporary-reference permissions
or infer storage from a backend representation.

For an owned class with the consuming `has_next`/`take_next` protocol, semantics
retains an alternate ordinary-call lowering in `ResolvedRangeIterationInfo`.
HIR retains that arena along with `RangeIterationStrategy::Consuming`, so its
source identities remain valid through generic instance reanalysis. It names
the original owned source, a distinct mutable cursor, the selected read-only
condition call, and the mutable owned-value call. Each written value binding
uses ordinary initialization and cleanup; no range/element loan is invented.
Verification checks concrete call declarations and their exact cursor receivers.
Ordinary iterator/sentinel lowering and parser recovery syntax remain separate.

When semantics marks an exact named return as an implicit move, HIR preserves
the source place value and adds one unary `HirValueKind::Move` as the return
root. That value carries the same ownership event, exact place identity,
borrow transport, and intrinsic identity as explicit `std::move`; HIR does not
reinterpret the return spelling or infer last use. Copyable concrete generic
instances retain their ordinary place value and therefore remain copies.

For a selected call or construction with omitted arguments, HIR lowers the
semantic model's exact default-expression suffix at the caller after every
written operand. The expressions use the selected target instance's concrete
semantic model and become ordinary typed `HirValue`s in the call's
full-expression. `HirCallArgument::defaultArgument` preserves provenance in the
ordered call plan. Constructor-initializer records retain both the complete
lowered argument vector and `explicitArgumentCount`, including implicit base
construction through a constructor callable with zero explicit arguments.
Neither HIR nor a backend relies on native C++ defaults.
Allocation of a selected ordinary constructor uses this same plan when its
arguments are concrete values, including when an empty forwarded pack leaves
only omitted defaults. Argument copy/move roles and default provenance come
from the selected constructor contract. MIR prepares those parameters before
allocating object storage; backend allocation emission uses the shared
consumed-argument retirement rule on both constructor outcomes. Concrete pack
expansion retains its existing explicit staging route. `HirValue::defaultArguments`
also retains the exact caller-expanded declaration suffix when a concrete pack
prevents a fixed-arity plan. HIR verifies that suffix against the selected
declaration's default-expression identities.
The selected semantic function declaration owns that identity even when its
executable HIR source is a separate out-of-line definition with renamed
parameters and no repeated defaults. Verification resolves the canonical
declaration through the exact selected function identity, not body syntax or
name lookup.

A by-value argument whose input is a built-in class assignment is staged as
`CopyValue`, not `MoveValue`, although semantics gives the assignment a value
result: that result is a copy of the committed destination, so the stage
copies the destination, and MIR places that copy directly after the `Assign`.
Only a copyable class result without borrowed state is staged this way;
semantics rejects using a move-only assignment's result.
MIR flattens the written pack
before staging those defaults, using the flattened parameter index and ordinary
prepared-owner failure/transfer rules. A non-final written pack is not newly
permitted: only this verified, implicitly appended default suffix may follow it.

A class binding initialized from an exact `nullptr_t` constructor remains one
ordinary construction in HIR. The source literal owns the constructed value;
lowering adds one source-less `nullptr_t` operand so MIR retains the selected
constructor's real argument type. A selected member `operator=` is represented
as an ordinary call with an explicit named-place receiver and exact right-hand
argument. Neither form is inferred from a public standard-library type name.

A declaration initializer or return operand with a contextual construction
lowers as itself, and
a source-less `DirectInitializer` then constructs the declared value from it.
Its first operand is the initializer's own value, any selected defaults
follow, and its call plan stages them exactly as a direct initializer's.
`HirBody::contextualConstructions` pairs each such value with its initializer.
The declaration's full expression ends with the construction, and
`initializerValueForSource` returns it for the binding or field it
initializes; a return directly consumes the constructed HIR value. Each entry
retains an immutable `SemanticContextualConstructionProof` issued by its
concrete semantic model, bound to the source expression and program snapshot.
This preserves the selected constructor when a generic destination was unknown
in the primary model, without retaining a second semantic model in HIR. The HIR
model checks every entry against that semantic evidence: the
selected constructor, parameter types and defaults, the constructor failure
channel, and the absence of a result borrow. MIR lowers it as any constructor
call; no MIR operation is added. The constructor's first argument may carry a
different source than the entry when `HirBody::sourceAliases` records that
argument as an alias of the entry's source, as when a reflected expression
lowers through a wrapper value. A selected constructor with a built-in owning
handle parameter (`UniqueOwner` or `SharedPointer`) keeps that handle's
unstaged transport and no call plan, as the same explicit construction would.

The bounded M-EXEC-01 invocation slices give an eligible ordinary call,
resolved class operator call, or ordinary constructor a `HirCallPlan`.
Eligibility is deliberately narrow: the
target is concrete and non-intrinsic; argument cardinality exactly matches the
selected parameters after caller-side default expansion; no pack expansion is
present; and every
parameter is a supported scalar/reference or passive fixed-array form, exact
class/lambda/owning-enum value, or the scheduled borrowed class input described
below. Native callback and function-item values retain their exact signatures.
Each owning role still requires its checked copy/move capability. Reusable
mutable temporary permission remains confined to ordinary methods, virtual or
not, and reusable `operator()`; the call keeps its semantic dispatch. Consuming
value operators also
receive a temporary stage with exact `Once` capability. Non-borrowing read-only
operators selected on an admitted fresh temporary also receive a plan so MIR
does not reconstruct their receiver. Unresolved deferred callables and
unsupported construction remain outside the slice. A fixed-arity lambda
invocation receives a plan as well, ordered by the lambda's selected
signature. Its closure receiver is a `ReadBorrow` of a closure place, a
`Value` stage of a fresh closure or of an explicitly moved cleanup-free
environment, or a `MoveValue` of an explicitly moved environment whose
full-expression obligation retains capture cleanup. A final pack expansion
keeps MIR's shared pack schedule, and an argument type outside the
ordered-argument vocabulary leaves the invocation unplanned, as it does an
ordinary call. A concretely selected `operator()` or namespace function item
uses the same exact target even when its generic source call still has a
deferred-callable base record; the instance's selected signature, not that
inherited record, plans each argument. In each of these plans, a derived
class object for a base-reference parameter is the same ordered borrow input
as in a direct call. A planned receiver is
a read or mutable borrow for a place, a value for a reusable value receiver, or
a `MoveValue` for an explicitly moved receiver. Ordinary consuming methods
and value operators retain the same exact invocation capability. A fresh
owned receiver uses `MutableTemporaryBorrow` plus `Once` capability: it aliases
the full-expression materialization instead of synthesizing an ownership move.
Conditional receivers retain their existing join slot. `std::move(this)` has
an ordinary Move value with an exact whole-This ownership event; HIR does not
infer it from a returned name or from the selected backend.
An ordinary method selected through a raw pointer uses the same ordered plan.
Its receiver stage names the checked raw-member expression and the pointee
type, with the semantic read-only or mutable receiver mode. MIR evaluates the
pointer once, projects the existing raw-dereference place, and stages that
receiver before arguments. Owning arguments therefore retain their ordinary
prepared-parameter transfer and failure cleanup even when their producer is a
fallible consuming extraction. The plan neither creates a checked lifetime for
the raw pointee nor changes the lexical unsafe permission or caller obligations.
Both the receiver stage and consuming call retain the raw-memory effect. A
declared-unsafe method additionally retains its own call obligation; staging
does not replace that contract with receiver permission.
An exact immediate nominal or stored-lambda field invocation authorized by
semantics inside consuming `this` instead uses `RetainedReceiver`. Its Move-shaped HIR value
records `retainedReceiverProjection` and creates no new drop obligation;
transparent grouping preserves that fact. MIR stages the exact field place
without physically moving it or transferring the enclosing receiver's cleanup.
Stored-lambda calls with fixed arguments retain an ordered call plan; concrete
pack calls stage the same retained receiver before expanding their arguments.
For the proved transparent unique-owner accessor form, `retainedReceiverOwner`
names the already-lowered accessor receiver separately from the returned loan.
Lowering does not re-evaluate the owner expression. MIR turns this identity
into the retained owner anchor while keeping the accessor result as the actual
call receiver.
An admitted direct class-value temporary instead uses
`ReadTemporaryBorrow` or `MutableTemporaryBorrow`; the input names the
unwrapped producer value and copies semantic access rather than rediscovering
freshness from `HirValueKind`.
For an ordinary call, each index recorded by semantic analysis as an ephemeral
argument borrow is likewise lowered as `ReadTemporaryBorrow`, with the
unwrapped producer, exact read-only parameter type, written parameter index,
and enclosing full-expression identity. HIR rejects duplicate, omitted, or
out-of-range semantic indices and never infers this role from a class-shaped
argument on its own.
An ordinary call or constructor may instead receive `MoveBorrowedTemporary` for an
exact fresh GTI call result whose class value carries borrowed state. This is a
transfer into the selected parameter, not a copy and not a loan of
the producer. The input retains the producer, parameter index, concrete
parameter type, and full-expression identity so MIR can reparent the one
source drop to the parameter and verify single destruction. The external
owner dependency remains separate from the transferred carrier's cleanup.
This bounded route permits a move-only iterator result such as
`source.begin()` to initialize an inferred constructor parameter, and a fresh
borrowed-view factory result to pass directly to an ordinary helper, without
weakening ordinary class-value admission.
This preserves a once-callable requirement even when exact overload selection
legitimately falls back to a read or mutable target. Ordinary constructors
require an exact ordinary constructor target, including an available selected
source-free generated-default body with zero arguments. Other default and
special copy/move construction use their separate verified lifecycle schedule,
not this ordinary-call plan. The plan
names a function receiver, when present, once and records each argument in
source order with its exact concrete parameter type. Constructors have no
receiver. An input role is value, class-copy value, class-move value, read
borrow, mutable borrow, read temporary borrow, mutable temporary borrow, or
move-borrowed temporary. A
class place is eligible only when it can be copied;
a class value is eligible only when it can be moved. The operand vector remains
source provenance; MIR consumes the plan as schedule authority for these
slices.

A contextual conversion, a condition's `operator bool` or a declaration's
implicit conversion operator, is an explicit synthetic HIR call whose receiver
operand is the already lowered source expression. For an overloaded
`operator->`, the conversion receives the field projected from the arrow
call. The arrow call, field access and conversion each have a distinct HIR
value, in that order. The conversion has its own target,
dispatch, failure, borrow, receiver, and call-plan identity, and the
conversion's result type and traits; the source value keeps its own. When one
source expression therefore produces both a value and an outer conversion
call, full-expression root mapping and `initializerValueForSource` select the
outermost lowered value and reach the producer through its operand. The HIR
model validates a namespace initializer's conversion call against the
semantic conversion rather than the source expression. An explicit conversion,
`Target(source)` or `int(source)`, lowers as the same receiver-only `Call`
value with the conversion node as its source and the converted value as its
receiver operand; it is never a `HirValueKind::Conversion`, which MIR treats
as a value-preserving wrapper. MIR never synthesizes a conversion call from
side metadata.

`HirValueKind::PackFold` is a separate bounded schedule, not a request for HIR
to interpret a general fold expression. Semantics has already selected one
non-overloaded free generic `void` target and proved that the source
pack occurs once in the target's read-only element position. The concrete HIR
value retains that declaration identity, the source pack and argument
position, its fixed named-place operands, and one exact resolved element-call
record per substituted pack type in source order. Each element record carries
its concrete type, selected function-instance identity, and a unique ordinary
`Call` value with the usual invocation-input plan. The fold's operand prefix
retains its fixed source inputs and pack; its suffix lists these calls in
execution order. Each call has fresh copies of the resolved named-input values,
so a scalar load or TLS first-use check is evaluated again for the next element
rather than cached across invocations. Its final input is a typed read-only
`PackElement` place naming one exact concrete parameter-pack binding and
in-range constant index. Verification checks the selected target/signature,
source-prefix copies, input access modes, unique call and projection ownership,
element order and type; MIR independently resolves the projection's traits.

The calls reuse ordinary MIR `CallInput` staging. In particular, a borrowed
prefix remains protected during a later named TLS argument's first-use
initializer, as required by the source execution contract. An empty pack is an
explicit fold value with no calls: neither its fixed inputs nor a TLS
initializer are evaluated. HIR neither reopens overload resolution nor derives
element calls from emitted template behavior.

This invocation-input plan is not one uniform representation of every source
expression. Admitted borrowed class inputs and selected ordinary/value-operator
calls use it; concrete packs, special lifecycle construction, conditional joins,
target reservations and result publication also have separate verified MIR
schedules. Unsupported unresolved calls or ownership shapes gain no execution
route by lacking a plan. General pack-expression algebra and generic static
initialization remain completion work. The source-graph initialization plan is
already lowered into the verified `Module/0` MIR body.

M-LIFE-01 maps each AST full-expression root selected by `SemanticModel` to a
snapshot-local `HirFullExpressionId`; HIR does not infer endpoints from
`HirStatementKind`. Lexical bindings and materializing values whose concrete
type requires cleanup carry typed `HirDropObligation` records; class records
retain the exact concrete destructor identity and whether their own declared
cleanup needs active-drop state. These records describe lifetime and cleanup
authority, not an evaluation schedule. Under the accepted D-EXEC-01 contract,
further slices must extend named concrete child roles to remaining expression
families and retain destination-materialization intent before MIR linearization.
Program initialization already retains its semantic step identity. HIR does not
select source endpoints, repeat borrow validity, or infer that vector position alone is sufficient for every
expression kind.

An explicitly defaulted default constructor retains its written declaration in
semantic selection, but HIR uses the same generated lifecycle route as an
implicit structural default: an exact source-free generated field/base schedule
when required, otherwise its verified structural lifecycle operation.
A defaulted destructor creates no `HirDestructorInstance`; only a
destructor with a source cleanup body has executable HIR and active-drop state.

`HirValueKind::LayoutQuery` preserves layout-query provenance while carrying
the semantic model's exact `uint64_t` constant and numeric literal value.
Lowering neither recomputes the target layout nor turns the operation into a
backend query. This distinct HIR kind lets structural tests prove that the
frontend-owned result survived the syntax/semantic boundary.

Defined wrapping, saturating, and checked-result arithmetic remains an ordinary
`HirValueKind::Call` whose resolved intrinsic identity distinguishes add,
subtract, multiply, and all three modes. Constant public-wrapper calls carry
the exact semantic integer or checked-result constant. HIR does not replace
these calls with native overflow behavior or reinterpret them as the checked
built-in operators.

Floating HIR values retain `float` or `double` semantic type plus an exact
GTI-owned `BinaryFloat` bit pattern for constants. Mixed operations already
carry the selected binary64 result type from semantics; HIR does not repeat
promotion or consult host floating behavior.

An overloaded assignment has a synthetic receiver value because its left
operand is represented by the assignment path rather than a standalone AST
expression. Semantic operator resolution therefore records the exact receiver
`ExpressionInfo`, including the dereferenced type, access, and nominal traits.
HIR copies that record and any resolved semantic place directly; it does not
reconstruct receiver meaning from the declaration symbol or dispatch-owner
spelling.

HIR carries no loan records (RFC 0004). MIR derives every loan, its parent,
access, stored dependency, carriers and endpoint from its own places and
control flow, and checks conflicts itself; HIR supplies the typed values,
bindings, places and call plans that derivation reads. The semantic model has
no loan either: bindings and range plans carry no loan field, and the
`parent` of a transported `SemanticLoanDependency` is a semantic-private
binding summary that HIR copies without reading.

A by-value parameter whose concrete type directly stores one reference is a
carrier shell for an existing external dependency, not a reference parameter
to the shell itself; MIR seeds its Stored entry loan from that type. A checked
carrier or exact stored-referent return keeps
`BorrowOriginKind::Argument`, the exact parameter index, and the returned
value's concrete type. HIR does not turn a shell field or projection into that
stored dependency; MIR lowering must transfer the entry loan explicitly, and
MIR verification rechecks the transfer.

A source destructor receives the same caller-owned reference-field entry as an
ordinary method. Its declaration identity selects the body; its concrete class
and mutable receiver provide the physical place. This entry does not acquire
another cleanup obligation for the object being destroyed.

For shared, exclusive and mixed multi-path carriers, constructor instances retain `borrowParameters`; call values
retain `borrowArguments`; function instances retain `returnBorrowParameters`.
These complete origin sets supplement the primary origin without fabricating
a merged storage root. MIR independently checks their publications and all
owner conflicts; neither HIR nor the backend infers a public wrapper's meaning.

Global-origin call values likewise carry the exact semantic place and access.
The semantic full-expression or retained-loan endpoint remains authoritative;
HIR neither treats static storage as a receiver nor replaces its symbol with a
backend address.

M-OWN-02 gives every concrete HIR body a `PlaceDomain` with one process-local
frontend-snapshot generation and a deterministic body ordinal, then lets
`HirValue` carry the semantic `PlaceKey` and ownership event selected for that
source operation. The generation prevents stale facts from separate analyses
from comparing as one domain; it is not persistent artifact identity. Body
qualification distinguishes concrete generic/function instances while
retaining the resolved root, field, constant-index, or conservative
dynamic-index projection. HIR does not rebuild
a key from value shape, repeat the source ownership checker, or answer overlap
differently. This first implementation carries fixed-array
read/move/reinitialization facts. Dynamic-index precision and general lifetime
epochs remain future proof work; they are separate from the explicit
normal-exit temporary/drop obligations.

HIR retains syntax provenance needed for diagnostics, lowering, and
optimization-coherence checks. `HirProgram::sourceValueIds` may map one source
expression to several concrete generic values; a source-level optimization
replacement is valid only when all concrete instances agree. Backends do not
receive this map: `LoweredProgramBuilder` consumes any required construction
evidence before publishing the backend contract.

Function and constructor instance keys retain type arguments and `uint64_t`
value arguments separately. A constructor key combines its selected
declaration, concrete owner, and ordered constructor-local arguments; its row
also retains substituted parameter types and the first instantiation site.
MIR function and constructor rows and the detached lowered inventory copy those
arguments and parameters so later verification never reconstructs inference
from native layout. The HIR-to-MIR and MIR-to-lowered coherence gates compare
the complete vectors, including a function value that does not occur in any
runtime parameter type.
Contextual braces have already become a concrete
fixed-array `HirValue` under the selected parameter type; HIR does not infer
their element type or extent. Forwarding one symbolic array extent to another
generic declaration preserves the parameter identity until concrete
substitution, so distinct extents cannot collapse into one instance.

[Execution §4.10](../language/execution.md#410-defined-runtime-failure)
requires each concrete checked detector to retain an exact bounded set of local
failure category/details and a canonical source anchor. Semantics remains the
producer of possible outcomes; HIR binds them to concrete detector operations
without choosing control-flow cleanup. A division or shift may have more than
one local outcome, so a single `mayFail` flag or optional category is
insufficient.

Local origins and propagation are separate facts. A checked arithmetic,
indexing, owner, observer, storage, allocation, or trusted host operation owns
its local outcome set. A source call or managed join merely records that it may
propagate an already formed record; it does not acquire a transitive category
set or replace the origin site. Conservative propagation can later be refined
by the one function-effect authority without changing this distinction.

`SemanticModel` now records a `DefinedFailureOperation` for each classified
source expression. HIR copies that operation without reclassifying it. One
operation may carry several `DefinedFailureOrigin` records because one lowered
expression can contain distinct detector sites, such as bounds and arithmetic
checks in an indexed compound assignment. Each origin owns a sorted unique
outcome set and a snapshot-local `SourceUnitId` plus line/offset anchor. Direct,
virtual, constructor, callable, and task-join propagation remain a
separate enum with no transitive category set.

After HIR, the backend-independent failure-metadata builder consumes those
local origins together with `SourceGraph`, `SourceManager`, and the
direct/project logical root. It applies the canonical pre-optimization rules:
definition anchors coalesce across concrete generic instances, outcome pairs
are unioned and sorted, logical names never contain incidental absolute paths,
and external names use exact source bytes plus the shortest lexicographically
least include route. In a package build, an external dependency reachable
only through a sibling module uses that interface's package-relative path
as the start of its route. Ordinary entry routes take precedence. This
fallback has no effect on name visibility.
The builder then assigns one-based `FailureSiteId` values and
computes the SHA-256 identity over the immutable descriptor serialization.

Staged constant evaluation computes the logical source table once per
immutable source graph, source manager and entry path in a frontend request.
Every staged HIR still gets its own origin validation, outcome sets, site
assignments and descriptor digest. An ordinary build creates a fresh table.

`FrontendResult::failureMetadata` owns that product. MIR copies it and maps
every local detector origin to its exact site; propagating calls remain
un-sited. HIR still owns only compiler vocabulary and snapshot-local
origin/propagation identity. It does not acquire artifact IDs, failure records,
cleanup edges, or backend representation policy.

### Async instances and await

RFC 0015, slice 1. An async function instance keeps its call type as
`returnType` (`std::task<T>`), sets `async`, and records the body's result
type `T` as `asyncResultType`; its return statements produce `T`. When the
program declares the scheduler's completion hook (the identity-bound
`gti_internal::async_completed` of `std.async`), instance discovery enqueues
it beside every async instance and records it as `asyncCompletionTarget`.

Semantic analysis selects the `std::awaitable` conformance block (the
concept is `std.async`'s) of the operand's concrete type and records the
plan; HIR lowers it into ordinary values. An `Await` value's `HirAwaitPlan` names, in evaluation order:

- `operand`: the awaited value. A temporary is owned in place; a named local
  or by-value parameter is moved, and `movedPlace` is that place;
- `waker`: an `AsyncCurrentWaker` value, the current frame's waker, which only
  an await plan in an async instance references;
- `suspend`: the call `await_suspend(operand&, waker)`, a read borrow of the
  moved place or of the materialized temporary;
- `resumeWaker`: a second `AsyncCurrentWaker` value, evaluated on the join
  path, so no waker value crosses the suspension;
- `resume`: the call `await_resume(operand, resumeWaker)`, which consumes the
  moved local or a move out of the temporary and is the await's result.

Both calls target the selected block's instances like any other call. HIR
creates no suspension: MIR lowers the plan to a `Suspend` terminator when
`suspend` reports true ([MIR async frames](mir.md#async-frames)).

## Optional Source Regions

The opt-in `LexicalV1` source-debug profile preserves accepted semantic
source bodies and initializer regions in deep-owned HIR tables. Collection is
descriptive and does not establish execution availability. The frontend default
remains `None`; these tables alone do not enable native local-variable debugging.
The frontend selects the profile before preamble lookup and semantic analysis.
Preamble and concrete-instance reuse must match the profile and retain valid
collected facts. Declaration-only functions are explicitly not applicable;
empty source-region inventories are collected, not inferred from missing rows.
Written source spans travel with body-local statement/value membership and are
independently compared with the accepted source before syntax is detached.

Module and TLS initializers, class field/static initializer bodies, and field
defaults selected by a constructor retain their exact accepted declaration,
concrete substitution and HIR value roots. A generated default constructor can
therefore contain real source regions. An explicitly overridden field default
does not appear among that constructor's regions. Empty generic packs still use
the concrete field-initializer analysis.

Initializer regions qualify their scope/local IDs by a deterministic body-local
region ID. `hirInitializerReachabilityBatch` binds each region to its actual
roots without rebuilding the body index per initializer. Verification compares
the owner inventory, roots, concrete binding/types and source membership. Missing
regions, sibling-instance facts and foreign roots are rejected. Accepted facts
remain private owned witnesses until a later phase strips the syntax anchors.

## Lifetime Erasure

Every HIR type is lifetime-erased by the one canonical erasure function. That
covers instance keys, value and binding types, and class, callable and
constructor instances. HIR carries each callable's signature lifetime contract
as declaration metadata for MIR. It carries no per-value lifetime application,
origin or region fact. Two instantiations that differ only in lifetime
arguments are one instance. `GTI_COMPILER_VALIDATION` asserts erasure when HIR
publishes an instance.

The HIR model's verifier cross-checks a text-signature function's published
text relays (`publishedTextFields`) against the semantic relay proof for the
same source, declaration, expanded parameter types and program snapshot
(`HIR text relay contract differs from its exact semantic signature and
proof`). Since L-OWN-02 phase 4 it compares only those relays: ownerless
parameter and field contracts no longer exist.

## Boundary

HIR owns concrete identity and typed executable structure. It does not decide
source validity, repeat overload resolution, own body-local CFG repair, define
object ABI/layout, or choose a backend representation. New syntax reaches HIR
only after semantics owns its meaning. New body-local dataflow generally
belongs in MIR. HIR is an input to `LoweredProgramBuilder`, not an input to a
production backend.

Current gaps and future instance/backend work are tracked in the maintained
[`docs/plans/implementation-sequence.md`](../plans/implementation-sequence.md),
the [language restriction ledger](../plans/language-alignment.md), and the
[optimization plan](../plans/optimization.md).
