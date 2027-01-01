# Semantic Analysis

Selective using declarations and namespace directives supply fallback
names to semantic lookup. The declaration catalog indexes both forms by
source unit at file and namespace scope. Lookup checks the enclosing
namespace path and the end of the declaration before considering a binding.
Block bindings travel with the lexical scope snapshots. Lookup reuses
visibility and returns the original declarations and overload sets.
Resolved expression identities lower normally, and block using statements
have no runtime effects.

Status: Current implementation.

`[[unsafe_owned]]` is class-declaration semantic metadata. Exact owned callable
transport checks concrete generic arguments independently, then treats that
class's raw representation as reviewed. Checked borrows retain their existing
place and loan obligations; transfer/share traits are unchanged. Recursive
capture inspection keys cycles by concrete type rather than class declaration.
The accepted call still lowers through existing exact callable identities,
consumption and cleanup in HIR/MIR; no backend ownership-name rule is added.

`[[unsafe_disjoint]]` is likewise class-declaration metadata. The range plan
records it as `disjointElements` when the selected mutable cursor's class
carries it, or when the range is a fixed array. HIR preserves the fact and MIR
loan verification is its only consumer.

`[[unsafe_drop_unobserved]]` is class-declaration metadata too. Semantics
reads it when deciding whether a class is a cleanup-bound borrow carrier; HIR
and MIR carry it as `unobservedDrop`, and the MIR program verifier recomputes
the same decision from it.

## Typed statement macro expansion

Procedural declarations are a distinct `FunctionDecl` mode. `name!({...})`
resolves the name without probing captured expressions. It requires one accessible,
non-overloaded namespace-scope declaration in another source file and one braced group. Local shadowing
applies normally; an ordinary callable never gains procedural behavior from its
spelling. The signature takes one by-value `std::syntax::tokens` or
`std::syntax::source` parameter and returns `std::syntax::expr`, without
generics, defaults, packs, member/operator forms or constraints.

Before argument analysis, `discoverMacroInput` consumes the symbol resolved
in the caller's scope and the invocation site. The ordinary resolver owns
namespace aliases, using declarations, shadowing, imports and re-exports.
`SemanticModel::proceduralInputKind` checks the resolved signature using the
same compiler capability identities for declaration validation and invocation.
A conflict, invalid signature or same-unit definition supplies no input kind.
This query runs after lexical discovery and excludes inactive declarations.
The active capability must agree with the selected opening brace. A source
capture cannot fall through to typed argument substitution. The verified
MIR interpreter distinguishes source handles from tokens. Range operations
check UTF-8 boundaries and preserve the written caller context.

For a cross-file macro in one logical module, body demand isolates the
provider's declaration context and visits only the macro and its required
compile-time helpers. The in-progress body set detects dependency cycles.
This path cannot advance the lexical walk across unrelated initializers.
The ordinary walk assigns each demanded declaration its lexical order
when it reaches it, skipping the checked body. A completed private macro
can be staged before that point. An ordinary constexpr call cannot.

Procedural definitions, like constexpr definitions, are checked eagerly even
inside trusted library units: reachable-body deferral must not postpone the
semantic facts required by expansion.

Completed procedural bodies and their constexpr helpers are type-checked and
lazily staged through the existing constant HIR/MIR closure service. An explicit
procedural request enables syntax intrinsics in the same MIR interpreter; there
is no AST fallback or host plugin. The ordinary constant profile still rejects
syntax capabilities, including capabilities nested inside persistent aggregates.
Procedural bodies and syntax-dependent helpers are omitted from runtime HIR/MIR.
HIR excludes procedural declarations by their declaration mode as well as syntax
capability types, including discovery through concrete generic analyses. Syntax
capability classes likewise have no runtime layout inventory, even under full
declaration discovery.

After field registration, semantics propagates syntax containment through
fields and bases to a fixed point. Type queries also inspect concrete generic
arguments. The resulting property restricts storage and calls and excludes
those instances from executable HIR. Only the built-in handle types have a
syntax kind. A containing record uses ordinary fields and lifecycle operations
in staged MIR, including implicit copies and moves with no constructor body.
Concept expressions may select a syntax signature without executing a call
or marking the querying function as procedural.

`std.syntax` declares `tokens`, `expr`, `span`, and `binding` through trusted
`@compiler_type` identities. Its intrinsic declarations are recognized only in
the trusted `std/syntax` unit and namespace, never by application spelling. The
syntax API supplies token count, text, kind and adjacency inspection; slices and
groups; validated locations; literal and safely quoted string-literal builders;
punctuation, keyword and definition-context
identifier builders; fresh binding/reference pairs; joining; expression
parse/splice; and located failures. Syntax values are available in procedural
bodies and constexpr helpers, but cannot be constructed or stored at runtime.
A helper that uses syntax is callable only in this compile-time closure.

`SyntaxArena` owns immutable request-local capabilities. Handles carry session,
generation, node and category identities; stale/foreign handles fail
predictably. Executor carriers are private transient values, checked against the
request's exact syntax types and handle table. Builders retain diagnostic spans
separately from lookup authority. Call-site tokens keep caller lookup, generated
identifiers use definition lookup, and fresh binding/reference pairs receive
unique contexts from the existing `MacroLookupContext` registry. Lambda capture lists use
the same local binding keys for duplicate checks, initial analysis and
specialization. Stored borrow paths identify the exact capture declaration,
so fresh names with identical spelling retain independent loans. Generated
local declarations retain their lookup unit independently of their caller-facing
source span, including types used inside generated lambda bodies.
For generated tokens, `MacroLookupContext` records the invocation's evaluation
order separately from the definition's declaration order. A generated closing
parenthesis can anchor a call without hiding a constexpr or consteval body
already available to the caller, including an implicit conversion constructor.
Generated identifiers still resolve in the definition's lexical environment.

Joins retain immutable backwards edges instead of repeatedly copying prefixes.
Node and edge allocation is charged immediately; flattening for text, slicing,
groups or parsing charges actual stored tokens/bytes before allocating. Virtual
output size and composed delimiter depth are bounded before flattening. An
iterative, cancellation-aware traversal avoids recursive host-stack growth;
empty shared subgraphs do not expand exponentially. This representation changes
no spelling, origin, lookup authority or configurable limit.

Sealing retains the expression AST and its token/text/origin graph before
executor teardown. It proves syntax only. The expression then enters ordinary
caller semantics, including type, access, ownership, borrowing and cleanup; only
successful analysis publishes an expression alias.
Borrow-provenance walkers follow that same retained expression alias when
proving parameter/receiver origins, stable storage and exact stored-carrier
referents. Loan retention follows the checked producer too, including closure
captures and carriers with several external owners. Grouping and expansion do
not erase those dependencies. This preserves references and borrowed returns
without granting a macro-specific escape rule; temporary/local storage,
carrier-shell returns and conflicting owner mutations still fail the ordinary
source-level checks. Nested procedural and typed
expansions share the outer macro limits. Procedural MIR work and syntax copying
share the request's `constexpr-steps`; syntax nodes, bytes, tokens and nesting
have separate configurable bounds. Cancellation is checked at instruction and
syntax traversal boundaries. A library failure retains invocation and definition
traces, and a resource failure identifies its configurable limit. A limit
reached while validating a call argument or receiver remains a resource failure
with its execution location; it does not become an argument type error.

A successful procedural result is reused within one analysis. A procedural body
observes only its definition, the compile limits and its argument tokens (kinds,
spellings, adjacency and opaque spans), so arguments written contiguously in one
source replay one evaluation wherever the same text appears. The replay charges
the recorded work and storage, allocates new hygiene contexts, moves every
location inside the producing invocation's arguments to the new invocation, and
is then analysed in its own scope like any other expansion. Generated or already
expanded arguments are reused only for the exact invocation and context that
produced them. Failed expansions are never retained.

Across compiler processes the driver can authenticate a fixed dependency's
[expansion or program](build-and-driver.md) separately. The HTML library in `examples/demo` exercises ordinary
module scheduling, source dependency invalidation and installed external imports.
Its grammar, owned node model, escaping and collection policy are GTI source;
no HTML spelling selects a compiler path. See
[RFC 0001](https://github.com/lang-gti-official/rfcs/pull/1) for its acceptance contract.

### Verified procedural host units

On a staging miss, `HirLowerer::lowerConstantFunction` seeds exactly the
demanded entry. Its instance worklist discovers resolved targets, including
untaken branches, generic substitutions, lifecycle operations and required
storage. Recursive edges reuse existing instance IDs. The existing body
scheduler resolves pending definitions and reports cycles. Signature-only
edges still fail only when execution reaches them. The staged HIR pass
currently rejects lambda bodies before MIR construction.

`VerifiedMacroUnit::extract` consumes the verified staging result by ownership
transfer. The unit retains the entire single-entry MIR graph, including
cleanup, effects, failure metadata and all pre-optimization charge sites.
It copies value origins and trusted syntax identities and resolves every
object query and raw pointer conversion layout before discarding HIR.
Unavailable layouts remain explicit failed queries. Only an executed query
can publish a native layout requirement. The caller still owns retry decisions,
diagnostics policy, the arena, cancellation, hygiene and remaining budgets.
The interpreter receives the immutable unit and those per-call resources.
No application analysis, HIR or staging cache participates in execution.

#### Reusing a verified producer

A producer is the executable program for one macro specialization. Its
caller supplies tokens, source positions, hygiene, current host inputs and
remaining evaluation budget on every invocation. Reusing a producer does
not imply that its previous expansion is valid. See the
[draft amendment to RFC 0016](rfc-0016-procedural-macros.md).

**Lookup.** The request checks its own prepared producers before creating a
staging worker. The locator names the definition by source owner, module,
declaration and qualified name, its ordered concrete type and value arguments,
syntax types, target and layout, engine, compile limits and validation modes.
Nominal types refer to their declarations. An unresolved or unrepresentable
identity cannot answer a lookup. The driver binds persistent proof keys to
the compiler image. The [saved library store](backend.md#saved-native-procedural-libraries)
uses a separate HMAC domain for records in
`~/.gti-macro-producers-v1/<namespace>/<key>`.

**Validation.** The locator only selects a candidate. Reconstruct the current
evidence before admitting its verified program.

- Follow private imports as well as reexports, the prelude and both directions
  of module implementation edges. This covers each helper's own lookup
  context. Keep source and package ownership, trust, selected parser tokens,
  source positions, compiled recipes, embedded bytes, exported declarations
  and the ordered resolution of each unit's imports. Sort units by stable
  path, preserving order within each unit. A new overload, a changed candidate
  or a formerly unsuccessful lookup changes this evidence even when the
  previous winner's body is unchanged. An arbitrary importer cannot introduce
  a candidate at a definition site. Its syntax, comments and body edits
  belong to the caller's analysis and expansion checks.
  Use the same closure for the partial HIR's source graph before verification.
  Preserve original unit IDs, trust information and contracts. Its failure
  metadata includes these units and every reporting site, even when a
  generated location points outside the closure. Application and ordinary
  constant metadata still use the full source table.
- In the defining unit, an invocation of a macro from that unit is illegal.
  For multiple procedural definitions with disjoint parser-owned body spans
  and no configuration directives or explicit invocations, keep every
  signature, delimiter, shared helper and the selected body. Omit sibling
  interiors only if no other reachable unit can see the defining unit. Hash
  the retained segments with relative positions, including namespace
  declarations, exports and intervening imports. Authenticate the original
  spans and line counts. A live view translates declaration offsets,
  warnings and diagnostic origins across changes in sibling widths or line
  counts. It cannot move a reference inside an omitted body. Missing
  lexical or span evidence keeps the full source.
- Keep package aliases, checked type and function facts and the content digest
  of each supplying archive on its own source units. A receipt without a
  known owner stays a dependency of every producer. An unrelated package
  using the same prelude cannot supply a declaration in this closure.
  Application `recordedBodies` schedules runtime
  work and cannot supply a staged body. Check the effective thread-runtime
  requirement of each consulted declaration, including projected ones.
  Validate target layouts and the stores available for republication.
  Keep the caller's existing native-layout requirement on its analysis.
  Staged macro HIR accumulates additional requirements from each concrete
  instance's own marks, which stay with the program even if the caller
  already required native layout. A missing fact cannot be replaced by a guess.
- Check tracked reads that shaped earlier declarations and replay the reads
  made during preparation against the current input snapshot. This includes
  missing files and failed package lookups. Check previous execution reads
  in the current consumer's scope. A different consumer supplies its own
  root and observes its own inputs on execution. Never interpret a relative
  path from a different caller as a read under the current root. Probing a
  rejected record cannot add observations to a successful attempt.
- Local numbering, traversal progress, visible and completed sets, pending
  definitions, constructor ordinals and remaining call depth do not name
  a specialization. Bind consulted functions by unique source declaration,
  verify the required concrete constructors, and reissue intrinsic control
  contracts against the same declaration in the live model. Validate each
  syntax capability by kind, compiler trust, source, offset and qualified
  name before mapping it into the private graph for full type comparison.
  Optional host handles outside the producer's imports give it no authority.
  Request deferred bodies through the enclosing analysis's normal retry
  mechanism, including from a nested staging worker. Reject a completed
  declaration placeholder or a stale contract. The old graph's private
  ordinals never identify a live diagnostic location.
- Check the remaining step budget, call depth and separate staging nesting
  bound. Each nested evaluation restricts the enclosing preparation to the
  depth it proved sufficient, including cleanup and executions of other
  macros. Reuse charges the original steps and propagates those bounds.
  The invocation itself still runs or replays against its actual budget.
  If a depth measurement is unavailable, do not infer extra room.

**Publication.** Body transactions own prepared programs, their observations
and publication. A retry or a cancelled speculative attempt cannot commit
a proof. A committed producer stays available through the analysis even if
the general constant-result cache evicts its entries. The editor also has
a bounded, process-private table for successive snapshots. Foreground body
queries can consume its proofs without publishing speculative answers.
A package compilation can hand its committed program to another frontend
in the same command. The receiver reconstructs the producing source
configuration with no package-supplied facts and validates the record
under that exact evidence. Only the driver's private in-process table can
answer this request. Any new persistent record binds the consumer's full
package evidence. Neither a package artifact nor an executable image can
act as a proof.

A shared record is saved only while the project cache and compiled packages
were absent at startup and every project record read since was written by
this process (`ProjectRecords`). A clean build can read previously saved
shared proofs. A shared slot names both specialization and dependency
evidence, so different package configurations can coexist. An eligible
project or editor checks its own record first. A record for different
static dependencies still allows an independent shared lookup. A matching
record that observes a changed input forces preparation, since an older
proof might predate a new file read. All disk records require authentication
and complete validation.

A build that may have used earlier records saves its proofs for its own project
instead: in the same store, but as another kind of record with its own file
name and HMAC domain. Such a record is bound to the complete key above, to the
canonical path of the project's cache directory and to a random value that this
directory keeps in `macro-lifetime-v1`. The first such save creates that file,
exclusively. A clean build, or one with saving off, never writes it. Without a
readable value, or when one process uses several cache directories, nothing is
saved for a project. Only a build that already counts as having used earlier
records looks for a project's proofs, so what it derives from one cannot reach
the shared proofs. The trust of a project's proof is that of the records this
cache directory has held, not of those it holds now. Deleting the directory or
its contents (`gti clean`) resets it. A restored proof passes the same checks
and has the same effects as a shared one.

A project keeps one such file per specialization. A later proof replaces it.
The [saved store limits](backend.md#saved-native-procedural-libraries)
apply independently of in-memory retention.

The authenticated record contains the whole verified MIR graph, concrete
helper and service mappings, value and statement origins, restrictions,
object layouts, failure tables, preparation steps, warnings, native layout
requirement and the pending callees it holds only as declarations. As for a
resident closure, a proof is unusable once one of those is complete. Its local
numbers stay within that graph. The codec binds the current snapshot and
reissues sealed function contracts from the current semantic model. It checks
the root, syntax types, failure metadata and remaining budget before reuse.
The ordinary closure path charges preparation and republishes warnings.
Fresh lowering checks a concrete class's static assertions once for that
closure, even if the same staging worker checked them while preparing a
different closure. Members of the same class instance can share the result
within the lowering. This makes the recorded preparation cost independent
of the order in which producers were staged or restored.
Saving must not change what a build writes. The record therefore also holds
what staging the producer adds to the build's own caches (`StagedEffects`):
each encoded staged program with the function and boundary receipts of its
checks, the library functions it looked up, and the names of the nested
constant results it leaves in memory. Restoring a proof publishes these again
without staging, as far as this build would: one that already holds a program
adds only the receipts of the finished program. The query names whether the
build keeps programs and receipts at all, because a proof saved without them
cannot serve a build that does. A digest ties the programs
and receipts to the contents of the bodies in the record: a proof in which
they were not sealed together is refused. A staged macro program read back
later is still decoded and verified like any other.

The project's caches and a package's receipts are trusted less than the proof
store. While a proof is prepared, the compiler proves again whatever they
supplied, and lowers a program they held afresh and compares it. The build
still counts and keeps these as reused. A proof that would rest on such a
fact without this is not saved.

A missing, evicted, corrupt or incompatible record takes the ordinary
staging path. Both paths run native admission before expansion or library
lookup. With compiler validation enabled, also verify the restored MIR.

With `GTI_TRACE_MACRO_UNITS=1`, count `macro-unit` lines ending in
`origin=prepared` for new units. A proof materialized in a new frontend
has `origin=restored`. Subsequent calls to the same in-memory unit emit
neither. Join `macro-proof` and `macro-library` by request. Proof states `hit` and `memory` skip staging. A `miss` or
`bypass` stages the producer. These counters do not imply expansion replay.
`GTI_TRACE_MACRO_PROOFS=1` adds driver reads, writes and evictions. The
query and instance digests identify the lookup. A project slot can hold a
previous query for the same instance. Compare its last successful write
before attributing an authentication refusal to corruption.

#### Native producer identity and execution

The versioned producer digest covers structural MIR, normalized declaration
and symbol references, source and failure mappings, resolved imports,
configuration, application and host targets, entry grammar and layouts.
Local instance IDs come from root-only discovery. External numbering is
translated by first use and declaration identity. Dynamic index selections
are numbered by first use within each body, consistently across ownership
events, place keys and MIR projections. The actual index computation,
constant indices and initialized storage remain in the digest. Caller
arguments and expansion contexts stay out of the producer. The digest is
evidence for comparison, never authority to execute or restore code. Set
`GTI_TRACE_MACRO_UNITS=1` to see extracted entries, concrete members and
per-invocation identities and step counts. Known runtime-only edges,
indirect calls, unavailable bodies or layouts and unaudited services block
native admission. An empty restriction set is insufficient for emission.
A host installs the native executor once before analysis threads start. The
driver's startup does so by default and
[selects the engine](backend.md#native-procedural-macro-worker). A host that
installs nothing runs macros in the interpreter. The native engine bypasses
the interpreter's expansion caches.
[Native replay](backend.md#native-expansion-replay) follows producer
verification and native admission. The frontend counts hits separately
from executions and checks the resulting syntax in the current caller. The engine is part of
every reuse identity, so a project built with one engine is analysed again
with the other. A macro the native engine cannot run is an error and never
falls back.
The executor receives the same immutable producer, remaining limits,
caller capture and cancellation hook as the interpreter. The worker derives syntax
from the caller's capture, producer literals and local syntax operations.
Validation checks their provenance and rebinds fresh identities in the
caller's lookup registry. Normal semantic analysis checks the sealed result.
The language server continues to use the default executor. A synchronous
observer may retain the verified producer on extraction for the
[controlled scalar host profile](backend.md#procedural-host-libraries).
Observing the producer neither runs native code nor changes expansion reuse.
The old raw-program procedural
evaluation entry point has been removed. Ordinary constant evaluation still
has its own verified MIR entry points.

### Typed expansion and caller lookup

`semantic_macro.cpp` owns typed `#macro` expansion independently of public
library names. The declaration's macro identity, not an attribute or public
spelling, selects that path. Every macro call requires `!`; missing markers
produce `GTI-S2124` with a machine-applicable insertion before the argument list
and a related declaration location. Marked calls resolve to typed AST arguments
or procedural raw input before argument analysis. Deferred typed parse errors
are published only for the typed alternative, preserving opaque input syntax. Macro/function overload mixtures at one qualified
name are rejected; macro-only overload sets use ordinary exact-first selection
with the shared representable-integer-literal fallback. The selected integer
type is a semantic fact on each cloned literal argument root. Nested argument
cloning and model deltas preserve that fact; expression analysis applies it
through the existing contextual-literal path, including signed minima. It is
not a runtime cast and does not introduce eager argument evaluation. A failed
signature probe leaves an unknown result type, preventing secondary unused-result
errors from an unrelated preceding expression.
Literal-only integer arithmetic uses the same fallback after ordinary operand
checking. Semantics admits a structural tree of unsuffixed integer literals and
built-in integer operators, queries the existing constant evaluator with normal
typed intermediate operations and limits, and caches only successful values in
the semantic snapshot. Candidate probes do not publish a destination conversion.
After unique selection, the existing required constant scalar publication record
carries the checked target type and value to HIR and verified MIR. Initializers,
assignments and returns use that boundary too. Typed macro cloning retains the
selected target on the expression root and checks the original arithmetic before
materializing it; the target is not pushed into the arithmetic leaves. No runtime
state, allocation, backend-specific evaluator or new syntax is introduced.

Signature selection and argument diagnostics use an isolated
semantic probe; its speculative flow, loans and syntax never enter caller
execution. Signature probing runs inside the owning request's body-demand
attempt: when a constraint needs a deferred constexpr definition, the owner
completes it and recreates the speculative snapshot before accepting either
its selection or its diagnostics. A probe never completes shared bodies itself.
The probe forks request context separately from semantic facts,
reads existing facts through a model delta and owns a copy of active loan
identities; it does not deep-copy the growing whole-program expression model.
When a probe stages a previously checked helper, it reads the implicit
return move from the same model as the return expression's ownership event.
This keeps the returned owner alive after the helper exits. A local event
shadows the inherited decision. Concrete generic instances still decide
implicit moves independently, using their own copy and move traits.
The expression-order cache and active full-expression cleanup frames are local
to a semantic-model snapshot. A probe starts with both empty: the context fork
temporarily detaches those two members while cloning the remaining request
state, then restores the caller before creating or executing the model delta.
The restoration is nonthrowing, including when the context copy fails. Active
loan flow, retained dependencies and identity counters are still copied.
Ordinary matched model/session clones retain their caches; a speculative fork
must neither reuse another model's expression indices nor consume its cleanup.
The source signature is retained only as a tooling occurrence, not an eager
call in executable effect/transport inventories. The actual body is
cloned with compiler-owned argument/pack substitutions and separate expansion
lookup contexts, then analyzed in the caller's ordinary place/ownership/loan
flow. Definition and invocation namespace/source/class domains stay distinct.
Concrete generic context and tracked caller origins accompany body tokens;
argument tokens retain their own origins. `SemanticModel` owns the checked
statement expansion for the frontend snapshot and its instance deltas.
Expansion lookup contexts also bound lexical frames: body tokens may see
locals introduced by their own expansion, while substituted arguments are
capped at their invocation's pre-expansion scope. A syntax-only lexical walk
identifies expression-parameter uses not shadowed by local binders before
cloning; ordinary symbols and typed places establish actual binding identity.
Caller-written lambda capture initializers retain those enclosing bounds;
their bodies use their own scope stack, and a nested macro captures that
fresh domain. Recursive-template detection likewise distinguishes a nested
callable body from a definition-expansion cycle; global expansion budgets
remain in force across both.
Assignments to expression parameters become ordinary place assignments to the
supplied expression, retaining its assignability, access and loan checks.
Automatic locals, moves and macro-owned loop exits therefore reuse ordinary
ownership flow and cleanup rather than an alternate macro lifetime system.
HIR's shared expansion query retains only a selected root, preserving inherited
synthetic-syntax stability accounting. Returned or copied HIR therefore keeps
its reached ordinary, nested and concrete-instance expansion descendants alive
after both the instance-analysis delta and temporary lowerer are destroyed.
It does not retain the whole semantic model as a lifetime workaround.

HIR lowers that expansion as ordinary statements and does not enqueue an eager
function instance for the template. Existing MIR branches, calls, ownership
events, failure edges and cleanup are the only executable representation.
There is no new runtime thunk, backend interpretation or public assertion-name
recognition. The confined structural profile and resource limits are specified
in [execution semantics](../language/execution.md#typed-statement-macros).
`[[deferred]]` is removed rather than routed through a second compatibility
engine. The syntax revision preserves the existing semantic expansion, HIR
and verified-MIR contract, including argument probes and caller provenance.

Explicit result macros add a semantic local-result region, not a hidden
function boundary. Its concrete result type governs return initialization;
reachable return snapshots are selected by the ordinary flow summary before
merging caller move states. A fresh lambda or demanded function body has its
own return domain. Only locals written in that exact expansion are eligible
for implicit return movement; a forwarded caller expression requires an
explicit move to sacrifice its owner. Reference/tracked-borrowed and direct
immovable results are rejected structurally until result dependency joins and
destination-passing construction respectively supply their missing proof.
HIR preserves the local return targets; MIR owns successful publication and
rollback cleanup. Void expansions without a local return retain their existing
statement-only path.

Member visibility is shared by semantic field/call/constructor/type checks and
completion filtering. `canAccessMember` uses the lexical class context, the
selected declaration's access and owner, substituted inheritance paths, and an
instance receiver's static type. Protected access through a derived context
requires a receiver of that context's type or a descendant; static members and
base-subobject initialization have no instance receiver restriction. Inaccessible
selected members use `GTI-S2007` with their declaration as related information.
The existing `AccessModifier` metadata carries protected sections through AST,
semantic symbols and LoweredProgram. HIR/MIR retain the existing resolved
field/call/constructor identities and execution operations; the declaration
planner preserves section spelling, while lifetime-slot constructor helpers
retain their existing semantic-authorized native-public representation.
Generic constructor initializer matching compares the substituted direct base
with the resolved initializer type during concrete reanalysis. Value-dependent
default eligibility is deferred only after proving an accessible default
constructor exists, so an open base argument cannot manufacture one beside an
argument-taking constructor.

## Unsafe expression permission

Value-producing `unsafe { expression }` uses the existing expression grouping
model with a retained keyword. Semantic analysis enters the same lexical
permission stack as a statement unsafe block, analyzes the operand normally,
then restores permission. Grouping queries keep the exact place, borrow origin,
access, callable boundary, ownership state and fresh-initialization source.
No new function or local storage scope is synthesized. AST cloning preserves
the permission keyword and expansion identity for concrete analysis. Advisory
tracking identifies each region by its keyword; expression warnings omit the
statement-only keyword-removal edit. Constant evaluation reuses existing
grouping and staged MIR execution rather than gaining a second operation rule.

## Header init statements

`IfStmt`, `SwitchStmt` and `RangeForStmt` keep a written C++17/C++20 init
statement as `initializer()`, with the parser-recorded extent of the written
init; `headerInitializer()` in `ast.h` returns it for any of the three. Range
for keeps it outside `lowered()`. Nothing in the parser wraps the statement in
a block, so the formatter, Tree-sitter and LSP see the source form.

Semantics owns the scope: `visitIfStmt`, `visitSwitchStmt` and
`visitRangeForStmt` open one scope, analyze the init in the enclosing
statement's loan-flow position and then analyze the unchanged statement inside
it, exactly as a block whose first statement is the init. The AST-walking
helpers that collect locals, borrows, text aliases or macro scopes visit the
init first under the same scope. `if constexpr` requires a `constexpr`
variable init (`GTI-S2057`). The compatibility constexpr interpreter runs the
init in its own scope before the statement, the same rule it applies to a
block.

HIR publishes that scope rather than rediscovering it: a statement with an
init lowers to an ordinary `Block` whose source is the statement and whose two
children are the init and the statement itself. The block shares the
statement's source but owns none of its full expressions, so the statement
keeps them. Verified MIR lowers the block with its normal scope exit, so the
init is dropped after the taken branch and on every `break`, `continue`,
`return` and propagation exit, and its loans end with the block.

## Local reference inference

`analyzeInferredVariable` resolves written `auto&`/`mut auto&` from the analyzed
initializer's referent type. Reference initializers enter the same loan-establishing
analysis context as explicit references, including mutable-use tracking. Ordinary
locals share `validateReferenceReferent`, `validateReferenceBinding` and
`recordRetainedBorrow`; range/generated locals retain their existing structural
contracts. Concrete generic reanalysis records the concrete reference, not a
second inference rule. HIR/MIR consume resolved binding/access and loan facts;
the backend never asks C++ `auto&` to decide type or lifetime semantics.

Fixed-array referents use this same path. `validateReferencePlacement` and
`validateReferenceReferent` admit the resolved array type rather than making
an exception for a generic range parameter. Exact binding checks retain all
extents. Semantic places and loans carry origin, access, reborrow and endpoint
facts into HIR/MIR; no array-specific lifetime system or nominal SIMD permission
is introduced. Existing MIR reference carriers and checked array projections
provide native execution without array copies or runtime extent metadata.
LLVM admission resolves loan-rooted array projections from the verified loan's
producer/referent type, including direct indexing of a returned borrow. MIR
provenance queries resolve an exact dereferenced capture slot to its entry loan;
selected fields/elements retain their separate identity. A same-typed captured
array cannot substitute another capture's loan at a call boundary.

Range structured patterns use these ordinary reference-local contracts. The
parser records a pattern over the existing range element binding; value versus
reference ownership remains the range's responsibility. Semantic analysis checks
exact arity, public direct fields or fixed-array elements, then records checked
reference declarations for each projection, using the written binding access
mode (read-only or explicit mutable). Mutable projections use the same
exclusive child-loan checks as ordinary mutable field/index references. Those declarations retain
field/index identity, parent loans, stored-owner dependencies and iteration scope.
HIR flattens them into the same iteration block, avoiding a second hidden owner
or a shorter nested scope. Its existing synthetic-statement ownership inventory
retains these roots after concrete semantic deltas expire, including the source
anchors used by verification and debug information. MIR and LLVM use ordinary reference/place lowering;
no backend decomposition or independent lifetime rule is introduced.

## Generic payload enum signatures

Nominal registration inventories class and enum identities and their ordinary
generic binders before resolving defaults and payloads. Demand-resolved class
and enum defaults share recursion detection and avoid declaration-order-dependent
type acceptance. Value defaults retain the existing earlier-visible constant
rule. A concrete enum type retains its
primary identity and complete canonical arguments. Overload signature equality
compares that nominal enum identity recursively, including reference parameters
and enum arguments inside generic wrappers; aliases of one enum still denote
the same signature. Existing substitution
produces its exact alternative types. Payload admissibility is revalidated
through aliases after field facts are available. Ownership, cleanup and
concurrency traits fold actual substituted fields, not generic metadata.

`SemanticModel::enumTypeFor` exposes retained exact signature rows to immutable
snapshot consumers. Semantic resolution and concrete instance discovery record
these rows through the existing substitution service; compiler-owned hover and
completion therefore use the same signatures without implementing generic
substitution in tooling. Replacing a primary descriptor invalidates its earlier
signature rows so pre-payload registration cannot leave stale field metadata.
Request reset clears those rows with the rest of the snapshot-owned catalog.

By-value layout traversal distinguishes exact class and enum instances, so
repeated use of a generic primary cannot hide a cycle through different
arguments. Growing class recurrence uses the existing structural nominal-growth
guard; finite decreasing nesting remains traversable. Owning-indirection
metadata is not a by-value containment edge.

## Payload enum equality

`==` and `!=` on a payload enum resolve to the trusted generic functions
`gti_internal::payload_enum_equal` and `payload_enum_not_equal` in `std/meta`,
recorded on the binary expression as an operand-argument operator with the enum
as its type argument. Each concrete instance's body is a generated match of
both operands (`payloadEnumEqualBody`), so ownership checks, constant
evaluation, HIR, MIR and the backend treat it as an ordinary call. The use site
first proves that every field type compares (`incomparablePayload`). A payload
enum is never an operand of MIR `Equal` or `NotEqual`; the program verifier
rejects one.

## Exact-owner construction

For one completed value of a class's exact owner type, semantic construction
first distinguishes a fresh produced result from a transfer of an existing
place. `SemanticModel::isFreshClassResult` uses the selected construction/call
identities and return type; grouping preserves that fact, but the Move
intrinsic does not acquire it merely from `ValueCategory::Value`. An exact
one-source class construction around a fresh result records
`ResolvedConstructionInfo::directInitialization` before overload selection.
It selects no extra constructor or lifetime and does not require a move
constructor. Compiler-private placement/storage calls are not one-source class
construction expressions and retain their selected lifecycle protocol.

`SemanticModel::directInitializationProof` issues an immutable, source-bound
construction proof only for that selected exact fresh-result rule. It binds the
immediate producer, concrete type and program snapshot; consumers cannot create
a proof for an ordinary invocation by presenting a matching class ID. HIR keeps
the concrete proof when symbolic primary analysis skipped a dependent branch,
without retaining or copying the entire concrete semantic model.

For a named source or explicit transfer, construction still selects that
owner's copy or move lifecycle according to the analyzed value category.
A generic by-value converting constructor instantiated with that
same owner type cannot outrank or resurrect a deleted lifecycle operation;
unrelated argument types retain ordinary inference/constraint selection. The
selected `ConstructorKind`, declaration and argument facts continue through
HIR/MIR. Completed-value optional publication therefore transports the selected
lifecycle value rather than invoking another converting constructor at the
private storage boundary. No public callable/container name defines this rule.
Stored-borrow and raw-field provenance pass through a direct wrapper to its
producer. The wrapper adds no invocation effects or new borrow permission;
ordinary producer validity, unsafe obligations and escape checking remain
mandatory. Tooling retains a selected construction occurrence whose hover
explicitly explains that no additional copy/move is selected.

## Declaration and return construction

An explicitly typed class or struct declaration may have an initializer of
another type that no assignment rule admits. `analyzeDeclarationConstruction`
then selects a constructor for it, through the same
`analyzeConstructorCallArguments` call a direct initializer makes, with the
initializer as the sole analyzed argument. Overload, access, ownership and
default-argument rules are therefore shared rather than restated. In this
contextual mode, selection considers only constructors whose
`ConstructorInfo::implicitConstruction` records a valid `implicit` modifier;
declaration collection rejects the modifier on copy/move policies, packs and
constructors that cannot take zero or one explicit arguments (`GTI-S2121`), and
the parser rejects it beside `unsafe`.
`SemanticModel::recordContextualConstruction` keeps the selection and its site
beside the initializer's own expression, call and construction records, which
still describe the initializer itself. When no implicit constructor
accepts the initializer, the selection's own `GTI-S2012` is dropped and the
declaration reports its `GTI-S2003`, with a hint naming the explicit form;
every other rejection keeps the selection's diagnostic. The construction records its program-storage and cleanup effects,
and conservative raw-pointer field origins, at the declaration, as the direct
initializer's expression would.

The rule runs where the exact `nullptr_t` construction does, for declarations
and field constructor initializers, and explicitly declared value returns
through `visitReturnStmt`. A selected contextual construction/conversion
already produces a fresh destination, so return checking does not reinterpret
the original argument place as a copy of that destination. A return destination
containing open type parameters, including a computed type projection, defers
selection to concrete semantic reanalysis. Concrete instances still enforce the
one-step selection and ordinary access and ownership checks. Ordinary
exact-type implicit return movement is unchanged.
It does not run for `constexpr` or
range-element bindings, reference fields, unions, abstract classes,
borrow-carrying declared types, or initializers typed by their destination
(brace lists, contextually typed calls and function names). Reference returns,
calls and assignment never consult it.

Bare class-valued returns use the same constructor selector with zero explicit
inputs and the implicit-only filter. They do not create a fake expression:
`SemanticEmptyReturnConstructionProof` binds the exact `ReturnStmt`, selected
construction and semantic snapshot. Concrete generic models issue their own
proof. HIR carries it in `HirEmptyReturnConstruction`, verifies the exact target,
defaults, statement result and full-expression root, and emits an ordinary
constructor call with the usual failure/cleanup behavior. Instance-delta resets
clear these records. Unknown raw-address fields stay unknown rather than
becoming trusted because the return had no written argument.

## Conversion operators

`operator Target()` is an `OverloadedOperator::Conversion` member named
`__gti_operator_conversion`; every target shares that overload set, and
`sameFunctionSignature` adds the resolved target to a conversion's identity,
so aliases of one target collide and `implicit` does not distinguish
declarations. `operator bool()` keeps its own `ContextualBool` member.
`validateOperatorDeclaration` admits read-only, `mut` and consuming
receivers and rejects parameters, `void`, references, text views,
borrow-carrying targets and the owner class.

One selection serves every conversion site. `conversionOperatorCandidates`
returns the source class's operators to exactly the target, with every access
and receiver. `conversionConstructorCandidates` runs the constructor
candidate loop of `analyzeConstructorCallArguments` as a probe: it collects the
constructors whose parameter types take the source, whatever access or
ownership selection would then require, and reports and records nothing. A
site whose source declares a conversion to the target and whose target also
has such a constructor is ambiguous (`GTI-S2122`); otherwise
`selectConversionOperator` calls `resolveOperator` with the exact target, and
with only implicit operators for a declaration. Receiver modes, loans, access
and raw-pointer effects are therefore those of any operator call. An explicit
conversion, `Target(source)`, `int(source)` or `bool(source)`, records the
operator on its `Call` or `Conversion` node; `explicitConversionReceiver`
names the receiver for the ownership, constexpr and HIR consumers that
otherwise locate an operator receiver by node shape. A declaration or declared value return records a
contextual conversion on its initializer or operand, in the map that holds a condition's
`operator bool`, and the declaration's sites accept the initializer through
`recordsDeclarationConversion`. Every contextual conversion now records its
target's program effect edge, so a condition's `operator bool` contributes to
initializer-order effects like a declaration's conversion does.

## Use-based accessor selection

An accessor pair (a read-only overload returning `T&` and an otherwise exact
`mut` overload returning `mut T&` to the same referent) is selected from the
use of its result, as the language rule in
[static semantics](../language/static-semantics.md#36-calls-and-overloads)
states. The decision is made before the call is analyzed, because the call
records its receiver loan and checks it against live borrows then; upgrading a
read-only selection afterwards would skip the mutable-loan conflict check.

The enclosing construct therefore supplies the use top-down. A `ResultUse` is
keyed by the child expression's identity and lives in request-session state
for the child's analysis (`ResultUseScope`), so no other expression can see
it. It lists the projections applied to the result, innermost first (a field,
a member call, an operator, or a `Bind` to declared target types such as each
candidate's parameter at an argument's position), and the access the
outermost use needs. Only the forms that can be or pass on an accessor result
consult it (`consultsResultUse`): calls, field reads, subscripts, groupings,
conditionals, unary operators and the comma. An `operator->` step evaluates
the use of `p->m` over its referent: a field read prepends that field to the
read's own use, and a member call keys its use, which already begins with
the member, to the arrow callee (`ResultUse::arrowCallee`). An assignment
through the arrow supplies no use and keeps the `mut` step. `accessorResultUse` walks the
steps over the referent type: a member or operator whose overloads all have
read-only receivers decides `ReadOnly` unless one returns an exclusive
(non-copyable) borrow carrier, which stays `Unknown`, one with only `mut` receivers decides
`Mutable`, and another accessor pair continues to its own use. An unresolved
step or a use no construct supplies is `Unknown`, which keeps the mutable
preference, so a missing context can only reject a program the rule would
accept, never accept an unsound one.

Selection is the only change: the chosen overload's ordinary call, loan and
borrow-origin facts flow through HIR and MIR unchanged, and MIR verification
checks them as for any other call. Body-local state capture saves the use,
and a lambda body starts without one.

## Native C scalar target facts

`NativeCScalarKind` identifies a C declaration family independently of numeric
width. `TargetInfo::nativeCScalar` resolves that identity to a numeric value
domain and layout for the selected target, not the host compiler. Accepted
macOS/Linux targets use LP64; Windows uses LLP64. Pointer-sized typedefs resolve
to their primitive C identity, and plain `char` retains its separate identity
with target-specific signedness (unsigned on Linux arm64, signed on the other
accepted profiles). `None`, invalid identities and unsupported targets have no
native scalar facts. A consumer must not substitute an equal-width family.
`fixedCScalarIdentity` records the underlying native primitive of the existing
fixed-width C ABI vocabulary: `int64_t`/`uint64_t` use long families on Linux
and long-long families on macOS/Windows. This is a declaration-identity fact,
not an extra integer-width distinction; consumers can canonicalize genuine
aliases without conflating different native primitives. GTI's `char` code unit
does not acquire C `char` identity through this query.

The trusted prelude declares the `c_*` families as ordinary global aliases.
Their private declarations bind `NativeCScalar` by declaration identity;
application spellings cannot manufacture the capability. Resolution produces a
primitive numeric type, not an executable nominal class. A type retains its
native primitive identity separately from its numeric value domain only when
it differs from that domain's fixed-width C typedef. Genuine aliases therefore
canonicalize, while equal-width `long` and `long long`, or plain `char` and
`signed char`, remain distinct. Exact overload matching, generic instance
identity, HIR hashing, MIR types and native declarations preserve that fact.
Numeric conversions and operations use the existing checked GTI rules; equal
width integer arithmetic chooses the higher C declaration family independently
of operand order.

MIR owns the selected target and validates native scalar identities across its
declaration, aggregate, callable and body type inventories. Lowered-program
verification requires the same target; native headers and C++ representation
consume these verified facts. Bindgen retains the primitive family supplied by
Clang rather than replacing it solely by bit width. Existing fixed-width GTI
types and GTI's distinct `char` code unit retain their meaning.

## Optional function results

Function result-discard policy belongs to the selected declaration. Callable
registration records `[[discardable]]` in `CallableDeclaration`, then publishes
it in `FunctionInfo`. Expression-statement analysis consults the resolved call
identity, never a public function spelling or the result's representation.
Signature queries expose the same fact. This only admits the existing discarded
full-expression path; HIR/MIR cleanup, failure and borrow rules are unchanged.

## Optional raw-address auditing

`RawPointerAuditMode` is an immutable frontend policy (`Off`, `Warn`, `Strict`).
Off is the default and bypasses raw origin/field traversal, result/effect
queries, loop substitution and wrapper assertions. Ordinary raw type/constness,
unsafe permission, checked ownership/loans, and explicit reference contracts
remain mandatory. Audit facts do not authorize HIR/MIR execution or backend
representation. In particular `RawReferenceAssertionInfo` is recorded even
with the audit disabled: the programmer asserts the raw validity/owner relation,
and the compiler verifies the resulting witness loan and escape boundary.

Warn and Strict perform identical inference. Semantic/query workers emit
typed warnings, split into observed violations, potential violations and
incomplete analysis. The frontend promotes these warnings only after the
requested frontend phases for Strict; promotion cannot poison query summaries.
A raw access that may overlap a live, incompatible checked loan is MIR's
finding ([MIR](mir.md#borrow-audits-hosted-on-mir)), reported from MIR's own
loan ends; semantics keeps the lifetime, witness and conversion audits. No
checked loan, cleanup schedule or native output may depend on audit mode.
Audit-only field-type queries look up existing declaration identities; they do
not register unrelated methods or change mandatory MIR symbol/place identities.

The remaining section describes the optional analyzer, not extra mandatory
conditions for compiling an unsafe implementation.

Local raw pointer flow retains address origins as existing `PlaceKey` values,
with the address source span and the binding dependency the address was
formed through when one exists. These facts travel with semantic scope/value-flow snapshots; joins
union possible origins instead of replacing a known source with unknown
validity. They do not create or extend loans. Unsafe dereference, indexing,
member writes and selected mutable receiver calls consult source availability
and the same checked-loan conflict/last-use machinery as ordinary accesses.
The backend does not reconstruct this rule from native pointer syntax.

An origin's monotone `possible` flag records path/call uncertainty, including
choices where the other alternative carries no known origin. Singleton origin
sets are not completeness proofs. Weak writes, loop substitutions and source
summary imports conservatively retain this flag; exact direct linear copies
can retain definite evidence. Potential facts cannot become demonstrated
violations merely because merging removed duplicate origins.

Class field symbols are established in active declaration order immediately
after member collection, before layout, stored-reference, borrow-summary, or
instance queries can first-reference them through lookup maps. This includes
interleaved static and instance fields; inherited lookup aliases and concrete
instances reuse the primary declaration identity. Hash/address iteration cannot
assign identities later consumed by printed IR. Symbols retain declaration-owned
field types before the catalog is sealed, in every audit mode. Isolated workers therefore retain
canonical projected field identities even when a constructor's class body has
not yet been visited by the caller; worker-local symbol allocation cannot
silently lose a returned field's provenance.

Explicit pointer type calls resolve to `RawPointerConversion` by the target
type, not a library spelling. Erasure adds a type-only provenance record with
no origin place; it grants no lifetime or access fact. Copies, joins and source
result queries retain it alongside the complete storage-origin records.
Conversion/result auditing reports a known contradictory restored pointee.
Lifetime invalidation and witness containment do not treat the place-less type
record as an allocation. Concrete HIR resolves dependent target type calls;
MIR lowers the inert operation to a tightly checked pointer `Convert`.

Symbols retain a projection-keyed raw-field map alongside direct pointer
origins. Field paths use the same resolved `SymbolId` and array projections as
ordinary place checking; designated construction and generated aggregate
copy/move preserve that map. Assignment replaces the affected map subtree,
while uncertain call writes weakly merge possible input origins. Scope exit
and owner replacement mark retained origin facts expired/invalidated, so a
later binding incarnation cannot silently revive an earlier address.
The traversal includes inherited fields and raw-bearing payload-enum
alternatives. Tagged alternatives currently share a conservative origin union
rather than variant-sensitive projections; enum pattern bindings preserve that
union. An observer of a stored pointer does not substitute the live carrier
shell as its origin.

Loop entry seeds temporary symbolic pointer-input origins. Copies and field
flow carry these symbols to actual memory-use sites; reachable backedges
substitute them transitively until the finite origin set closes. A reseat
before use removes the input symbol. Merely carrying an expired address across
the backedge is not itself rejected. Nested callable bodies isolate this
transfer state. Deferred bridge uses retain shared backedge-origin/diagnostic
records, allowing call-contract finalization to demand a fully resolved loop
use without replaying source execution or dropping known lifetime facts.
Namespace raw storage also receives loop-input symbols. Source write effects
through loop-carried aliases defer their destination substitution and weakly
close projected writes over backedge symbol facts before checking deferred uses.

At an `if` join, complete borrow dependency sets and enum alternatives merge
only arms that structurally reach the continuation. An arm ending in `return`,
`break`, `continue`, or a non-returning call contributes no continuing value;
it is not an unknown supplier. This uses structural flow, matching MIR's CFG,
so ordinary constant conditions still retain both structural edges. The
conservative loan union and move-state analysis remain separate. MIR continues
to verify attached transport facts against independently reconstructed flow.
If neither arm continues, unreachable syntax retains the conservative join for
semantic diagnostics; no continuing MIR value publishes that join.

Loop entry also drops the complete borrow dependency set of every writable
binding in scope. The single body visit cannot prove an incoming alternative
for every backedge iteration; a dominating construction inside the body can
establish a fresh set. A binding nothing can write keeps its set: only a move
ends it, after which value flow rejects any read reached through the backedge,
and loan flow keeps a read-only reference's referent unwritable while a later
iteration reads it. Each loop records the bindings it dropped, so a selection
that needs a missing set names the loop boundary in its `GTI-S2067` hint.

Source calls query normalized raw-result origins before caller memory uses and
alias writes. A request-local cache keys the selected function or constructor
and concrete owner/function type and value arguments. An isolated ordinary
semantic instance worker analyzes the body; it does not reenter or reset the
active caller and is not a second execution engine. Results retain separate
raw-field projections. Formal, receiver and global raw inputs substitute the
caller's current origin facts (including omitted default arguments), while
addresses produced from callee-local/by-value storage are expired and actual
global addresses keep their place identity. Global pointer inputs are symbolic
in cached summaries, not snapshots of the first caller's value. Source and
generated-default constructors collect field origins; generated copy/move
construction preserves existing maps. Imported facts retain lifetime-ending
flags and participate in the ordinary checked-loan/write machinery.

Each query worker is a fresh analyzer that copies the caller's current semantic
model and value flow, so a nested query observes exactly the caller's facts at
the demand. Its catalog is a sealed snapshot of the request catalog; because
the catalog is sealed before body analysis and asserted unchanged across every
instance analysis, all snapshots are identical, and a worker takes one released
by an earlier query from the request-local query state instead of
re-registering every callable declaration. Resolving a raw origin's root place
back to its binding compares each candidate binding's declaration key (source
unit, name span, generated lexeme) with the identity's `SymbolRecord`; this is
the relation `symbolForDeclaration` establishes, evaluated without a hashed
lookup per candidate. A root that no live binding names (an ended scope, or
another body's local) still visits every namespace symbol of every unit, and
the per-query model and value-flow copies remain the audit's dominant cost on
library-heavy programs.

The same workers collect raw memory-access preconditions: normalized input
origins, read/write permission, and whether the operation checks loans or only
address lifetime (pointer arithmetic). Import substitutes actual caller facts
before mutation invalidation and checks the caller's existing loan flow, with
diagnostics anchored at the invocation. Requirements propagate through source
helpers and constructors; loop uses retain their original loan-flow context.
Operator resolution supplies a nonowning normalized invocation view while its
exact receiver expression or synthetic receiver place and argument slots are
available. Ordinary, contextual, and projection operators use the same access,
result, write, and invalidation helpers. Projection results retain the selected
member's relative field paths rather than replacing it with the whole referent.

An exact concrete lambda type may carry an access-free fact obtained from its
ordinary body analysis. Inert copying/comparison does not create a raw access;
unknown source, foreign, or non-proven primitive execution prevents that proof.
Source summaries separately record access completeness, so an unresolved nested
call with no currently known origins cannot certify an empty precise summary.
Identity-bound address-conversion/transport and checked-carrier observation
primitives are classified by their semantic operation, not their public name.
Restoring swap/exchange/indexed swap is access-free only for a concrete semantic
relocatable type whose existing structural active-cleanup query is false;
possible source cleanup prevents this proof. Lexical wrapper cleanup alone
does not imply user execution when all of its owned components are passive.
Checked-reference returns collect projected raw fields too, so operator-arrow
and ordinary reference helpers cannot certify an empty raw-field result merely
because the returned carrier is borrowed.

Dynamic access-free proofs use existing resolved virtual-root/member facts:
either a canonical unprojected owning receiver identifies one concrete class,
or every effective target in a sealed nongeneric declaration family must have
a complete, empty ordinary access summary. Open generic families, unknown or
foreign/bodyless targets, recursion, and query limits block the proof. This
waives only access fallback, never unresolved dynamic result/write facts.
Erased callable allocations do not retain a concrete subtype in these checked
places; their open target families therefore remain conservative. Unmatched
carried raw-field paths (for example derived fields behind a base reference)
are checked conservatively, not dropped. No callable effect type system or
second source-execution/call-graph engine is introduced.

The same ordinary assignment visitors collect normalized raw-write effects for
source functions and selected constructors. Destinations are global/static
storage, mapped checked-reference formals, raw-pointer aliases, or method
receivers; values retain the same projected origin records as returned values.
Call-site import runs after conservative mutation invalidation, so a proved
fresh setter can establish a new origin. Exact destinations in a structurally
linear ordinary function body permit replacement; constructor write effects,
conditional control flow, ambiguous aliases, and dynamic indices weakly union
facts. Constructor writes remain weak until initializer dominance is proved;
their returned receiver-field origins are still collected precisely.
Namespace flow is not part of lexical scope snapshots, so writes in caller
branches, short-circuit/conditional expressions, and loops also remain weak.
This can conservatively retain overwritten facts within those regions; an exact
unconditional reset after the region can still replace them.
This bounded linearity check classifies
control structure, not source execution. Failed or recursive write queries
retain unresolved facts on possible raw-bearing destinations. Function,
constructor, destructor and lambda declaration analysis saves and restores
namespace raw-flow state: checking a body is never execution of its writes.

Class static fields are the same program storage. Their declarations live in
the sealed class catalog, so body analysis copies each one into value flow,
keyed by its declaration as its place identity is, when the catalog is
sealed. Qualified and in-class unqualified accesses, root-place resolution,
call-write import, query-worker input seeding and the declaration save/restore
all use that copy, so raw writes never mutate the catalog that query workers
share.

Lambda/deferred calls currently have no exact write substitution; they weakly
mark raw globals and mutable raw-bearing actuals unresolved. Lambda captures
retain their raw fields using capture-binding projections in the ordinary
value-flow map, so later reseating the source binding cannot change the captured
alias. Unsupported callable effects follow carried mutable raw origins to
known raw-bearing destinations, without marking unrelated locals.
Source-destructor effects similarly follow stored mutable aliases and retain
unresolved raw-global writes when source cleanup can run, including value
temporaries and scope exits. These conservative boundaries preserve existing
expired/conflicting facts and permit inert transport; they are not precise
destructor/captured-alias write summaries.

Each independent top-level demand is bounded to 32 active bodies and 2,048
distinct family entries. Its nested summaries never participate in cross-root
reuse. Completed top-level outcomes have a separate 2,048-entry cache; when full,
further demands are evaluated uncached under the same family budget. Thus cache
warmth or declaration order cannot change completeness. Lightweight diagnostic
evidence is interned separately from bounded heavy summaries. Query
workers and staged constexpr workers preserve both request-local query
accounting and the existing constexpr work/depth budget. Their mutual calls
cannot restart either limit; mutable body-analysis state remains isolated.
This changes neither constant eligibility nor the staged execution engine.
Recursive,
dynamically dispatched, failed/budget-limited queries, lambda/deferred-callable raw
results, and raw-bearing source results with expanded parameter packs preserve
an unresolved-source marker. Constructor-relative self addresses and raw fields
behind unresolved stored checked references do likewise; concrete retained
loans are resolved first, without recursively treating borrowed fields as owned
storage. Memory use/borrow assertions report incomplete analysis for these
markers; inert transport and comparison remain permitted. Abstract source dispatch signatures remain
unresolved even without a body; readonly receivers still carry mutable raw
aliases whose possible write destinations must remain unresolved. Native,
statically selected bodyless, and runtime-bound outputs instead retain the
explicit unsafe unknown-address boundary. Unknown outputs never
erase other known or unresolved facts.

Complete, valid aggregate-result queries own their projected output maps;
foreign or unresolved results additionally retain conservative raw input and
reference/receiver-derived origins. Temporary member/index projections use the
ordinary field/index paths. Unsupported raw-bearing expressions keep available
origins plus an unresolved marker, never an empty precision claim. Complete
write summaries also supersede the older input-union fallback: a proved
no-write method must not manufacture a receiver-shell origin in a null field.
Unknown mutable receiver/reference effects still preserve possible writes by
weak union. Scalar pointer results and unresolved effects remain conservative;
these summaries are not a complete interprocedural alias proof.

Explicit result regions resolve to existing declaration-relative
return-origin/access facts. Inference cannot replace an explicit contract,
including an invalid one. Normal return checking proves it. A direct raw
dereference returned in lexical unsafe additionally records
`RawReferenceAssertionInfo`: a resolved witness place and checked reference
type. HIR synthesizes that witness input and lowers the assertion to the same
typed raw-borrow MIR operation; no private source declaration or public-name
recognition is needed. The backend validates and consumes the MIR loan.
Known raw-input obligations propagate through source wrappers and receiver/
aggregate-field transport. Reference fields use stored-loan dependencies to
resolve their external referents. Polymorphic raw-assertion bodies report
incomplete optional auditing until their dispatch-family observations are
represented. Source-produced output facts use the bounded queries above;
this does not imply complete campaign or release acceptance.

## Primitive text concatenation

A counted `StringView` has no source class body. Binary `+` selects the
`gti_internal::text_view_concat` adapters only from the trusted `std/string`
source unit. Semantic selection validates their source bodies, exact signatures,
non-borrowing owned result and ordinary argument compatibility, including the
existing call-scoped temporary-reference proof. Public alias names and
lookalike user functions do not establish the capability.

`ResolvedOperatorInfo::operandArguments` distinguishes these receiverless
source calls from member operators. Both operands are parameters in program
storage effects and temporary-consumption accounting. HIR lowers the selection
to an ordinary `Call` with an ordered argument plan, including temporary borrow
materialization. MIR and LLVM need no string-specific concatenation operation.
The source functions own reserve/copy policy; `std::string`'s member operators
own append and consuming-receiver reuse. Result ownership is independent of
input view lifetimes, while views of the result retain their ordinary owner
requirements.

After ordinary operator and borrow checking, literal-only text-addition trees
carry `LiteralTextConcatenation` facts: the trusted two-view source factory and
the combined byte count. Leaves must be string literals (possibly grouped),
and joins must select the trusted `std/string` operations with the factory's
exact owned result. Variables, calls, conversions and user overloads do not
qualify. This is executable folding, not a new constant-expression eligibility
rule. Semantic records retain the original selected overloads for tooling.

HIR flattens each maximal eligible tree once, using decoded literal bytes,
then calls the existing factory with the combined static view and an empty
view. It retains the owned result and normal MIR call/cleanup path, but omits
intermediate owner allocations. Per-node metadata stores sizes and identities,
not copied prefixes, so compile-time storage does not grow quadratically.
The source factory still owns allocation, overflow checks and copying into the
final owner. No backend-specific folding or runtime ABI is introduced.

## Exact structural member signatures

Source member requirements carry a typed receiver, exact parameter types/access,
and an exact owned result. Their synthetic bindings are tooling identities, not
runtime variables or loans. Concept parameters have semantic generic identities;
dependent compound arguments substitute through the existing type machinery and
canonical exact class specialization selector. Eager concept resolution follows
class/specialization registration; primitive constraints needed during class
registration resolve lazily. No formatter or stream spelling selects a rule.

Generic body analysis uses only signatures guaranteed by its requirements,
checking argument and receiver access plus the retained unsafe-call obligation.
Safe structural facts imply the weaker unsafe capability; the reverse does not
hold. The existing conjunction/alternative fact calculation preserves that
direction, including forwarded requirements. Concrete instance analysis selects
the ordinary method and publishes the normal HIR/MIR call. A requirement whose
subject is a dependent compound type, such as a class instance or lambda whose
signature names enclosing parameters, first consults active facts and then
inspects the subject's own declaration after ordinary substitution, using the
same exact signature matching as a concrete type. Only a bare parameter relies
on facts alone; a bare argument that itself needs member lookup fails closed.
Comma-pack fold targets
may carry requirements: each concrete element passes ordinary instantiation and
constraint checking before a resolved fold can enter HIR. Signature requirements
do not create a second executable call path or bypass actual borrow checking.

A member call selects required, fixed-array and text-view members on the
receiver type of its written member access (`memberAccessObjectType`): the
object's type for `.`, and for a checked `->` the referent of the selected
`operator->` result. A `T&` arrow into a constrained parameter therefore uses
`T`'s requirement facts, and a `std::string_view&` arrow reaches the builtin
view members. Keying these on the written object instead let `b->size()` fall
through to ordinary symbol lookup, which recorded no call and no diagnostic;
the target-less call then reached the C++ backend as `GTI-B0001`. A rejected
arrow step has already been diagnosed by the callee's analysis and selects no
member.

The counted text view forwards source members to trusted declarations in
`std.string_view` and uses `std.string` adapters for owning operands.
Overloads prefer exact matches, with the ordinary fallback tier for fitting
integer literals and call-only read borrows of temporaries. Semantic
resolution keeps the receiver as the first argument to the selected
source function. HIR and constant evaluation use that argument order,
and editor signatures show the written member.

Semantic analysis is GTI's authoritative language layer. It resolves meaning
over the syntax-preserving AST and records facts in `SemanticModel`; HIR, MIR,
backends, and language queries consume those facts rather than repeating
lookup or type inference.

The public dependency boundary has three layers. `semantic_core.h` owns IDs,
places, semantic types, traits, and basic expression/binding facts. Built-in
place updates alone retain their selected arithmetic type, including symbolic
types in numeric generic bodies. Copies into HIR and MIR share that immutable
type.
`semantic_model.h` owns published records, `SemanticDatabase`, `SemanticModel`,
queries, and instance-analysis results. `semantic_analyzer.h` is the narrow
`SemanticVisitor`/`SemanticInstanceProvider` facade. HIR, the frontend result,
backends, drivers, and LSP state include the model or core contract rather than
the facade. Declaration registration, lookup, overload selection,
flow/lifecycle analysis, generic reanalysis, and AST visitor algorithms remain
one request-local authority but compile behind a private implementation
contract. `semantic_analyzer_impl.h` contains the single
`SemanticVisitor::Impl` state owner, nested records, and method declarations;
it is not a public or cross-phase header. `semantic_analyzer.cpp` owns only the
public facade. Body/constexpr visitation, ownership and borrow rules, call
resolution, type/generic resolution, declaration/catalog processing, and
program/value-flow finalization compile in the specialized
`semantic_*_analysis.cpp`/`semantic_*_resolution.cpp` units. Post-check
artifact export selection compiles separately in `semantic_embedding.cpp`.
Snapshot/database operations compile in `semantic_model.cpp`; canonical type
rendering compiles in `semantic_type_printer.cpp`.

## Structural Relocation Facts

Structural relocation is recorded in `SemanticTypeTraits::relocation` as
`Unavailable`, `Structural`, or `Bitwise`. Semantics derives it from primitive
capabilities, concrete bases/fields/captures, generated movement, declared
cleanup, and borrowed-state restrictions, not from a public library spelling
or emitted C++ traits. `std::relocatable` and `std::bitwise_relocatable` are
ordinary source concepts over declaration-bound private constraints. HIR
preserves the trait; MIR replays its structural proof before the backend may
select a bulk relocation. It is independent of assignability, transfer/share,
and the MIR defined-failure proof: an empty-destination transfer does not prove
that replacing a live destination can skip cleanup.

During generic body checking, dependent fields retain relocation guarantees
from their type parameter's declaration and active `requires` clause. The
ordinary aggregate query composes those facts through fields and payload
alternatives; it does not grant unconstrained parameters relocation or upgrade
structural relocation to bitwise relocation. Disjunctions retain only guarantees
common to every branch. Concrete reanalysis and MIR verification still derive
the final traits from actual substituted types.

Lifecycle, cleanup, and transfer/share queries distinguish an exact type cycle
from growth of a generic substitution. A closed non-generic declaration breaks
that substitution dependency: `Wrapper<Envelope>` containing an `Envelope`
which itself contains `Wrapper<Leaf>` is not a growing generic recurrence.
The queries still inspect the leaf's movement, cleanup and concurrency facts,
and retain exact-cycle checks across that boundary. Uninterrupted nondecreasing
generic recurrence remains conservatively bounded. MIR independently derives
relocation from concrete instance identities; it does not accept a semantic
trait simply because a wrapper's name appeared earlier in a query.

Transfer and sharing conditions can query the same nested type many times.
One nominal visit evaluates each policy subject once and shares both capability
bits between its conditions. Its enclosing substitution, recursion path and
thread boundary govern that visit. Queries for borrowed state read the ownership
classification directly.

`ClassLifecycleInfo::generatedDefaultBaseConstructor` records the exact base
constructor selected for the bounded executable generated-default family:
nongeneric owners/bases, no derived instance fields, and an
exact zero-parameter source base constructor. Construction carries ordinary
constructor-failure propagation; HIR consumes this identity rather than
reselecting a constructor. Independently, `generatedDefaultFieldInitializers`
selects a concrete generated constructor schedule when the ordinary structural
default is already available and all instance fields have declaration
initializers. Those defaults carry constructor failure propagation even without
a source constructor declaration. HIR preserves each exact initializer and MIR
owns partial-object rollback. These facts change representation of already
permitted construction, not source overload availability or omitted-field policy.

## Analysis Order

Named nested classes/structs have explicit semantic enclosing-class identity,
declaration access and an owner's direct nested-type inventory. Registration
recurses through lexical class bodies before resolving members, aliases and
lifecycles; type lookup and constructor lookup reuse those same identities.
Access checks include every enclosing type, and nested method analysis cannot
borrow an implicit outer instance. The first profile admits non-generic owners
and generic children; generic-owner capture requires preserving specialization
arguments in nested identities and is rejected before HIR. HIR/MIR retain
ordinary nominal types and existing lifecycle operations. Lowered declaration
parent/owner identities preserve nesting separately from namespace scope, so
the C++ planner never opens an enclosing class as a namespace.
The C++ representation gives each child an independent namespace-level native
identity derived from its resolved declaration/source identity. Text-planning
views do not mutate the sealed lexical declaration tree. Ordinary layout
scheduling follows bases and by-value fields, not enclosing scopes: mutually
pointing children remain finite even when each outer type stores its child.
Representation friendship preserves semantic-authorized lexical access. Native
constructors are callable by lifetime-slot helpers; semantic constructor access
still rejects unauthorized source calls. Deferred/concrete body contexts retain
enclosing static members without adding an enclosing receiver, and
generic children reuse ordinary concrete-instance naming. These choices do not
alter GTI visibility or introduce an outer object.

`SemanticVisitor::check(const Program&)` is staged because later facts depend
on declaration-wide registration. It currently:

1. registers namespaces, aliases, namespace/class type aliases, enums,
   concepts, and primary class/enum generic binders, then resolves nominal
   defaults against the complete primary identity inventory;
2. resolves concepts and aliases after primary class identities exist, then
   registers canonical exact class specializations before resolving
   inheritance. A class or enum generic parameter's inline concept constraint
   is recorded in step 1 but resolved only after every concept resolves,
   because the concept's requirement types may name aliases or classes that
   step 1 has not reached. Class and enum type defaults resolve in step 1 with
   their constraints deferred for the same reason; step 8 checks each default's
   closed components at its declaration, whether or not a use selects it;
3. registers function generic parameters and namespace symbols;
4. collects root native-storage symbols, class members, and summary-only
   namespace-global storage identities;
5. resolves inherited members, stored-reference contracts, and function borrow
   summaries;
6. derives transfer/share facts and validates inherited interface capability
   requirements;
7. records class types and lifecycle facts, validates alias target constraints,
   then seals the declaration catalog;
8. copies namespace-symbol value state into the body-owned value-flow session
   and analyzes declaration bodies in a resumable lexical pass (see "Body
   Order And Demand" below);
9. finalizes callable forwarding and argument contracts; and
10. finalizes the program-initialization plan and semantic occurrences.

Sealing also freezes each nonempty overload set. Copies of those sets in
value-flow snapshots share read-only candidates. Registration, concrete type
substitution, and rebinding to a copied catalog edit a private list. Candidate
declaration pointers in a copied catalog still refer to its own records.
An expression-requirement worker inherits its caller's namespace bindings and
flow facts for globals. It refreshes those indexes when registration extends the
catalog or a snapshot rebinds its callable records. A fork that shares the
exact catalog seal can use its existing bindings immediately.

Sealing records whether the catalog contains a compiler-recognized thread
handle, mutex storage, or lock token. On a restricted target, calls and
constructors inspect their nested types only when one of these capabilities
can occur. Scalar atomics are available under both profiles. Requirements on
individual operations, including atomic wait and wake, are checked separately.
A resumed registration recomputes the catalog fact when it seals.

After an otherwise valid program check, `Frontend` applies the immutable
artifact `ProgramRequest`. Executable requests admit no exports. A dormant
library request rejects `main` and process-lifetime callback adapters, resolves
each requested qualified name to exactly one non-generic namespace source
function with a body, validates the ADR 026 signature and C-symbol families,
and publishes a public-symbol-sorted `SemanticEmbeddingPlan`. This is artifact
policy rather than GTI source meaning, but semantics remains the sole authority
for declaration identity and boundary-type eligibility. HIR and later phases
consume the selected `FunctionId`; they never repeat lookup by spelling.

Closed executable requests (the explicit `requireEntryPoint` policy) and
embedding library requests enable source-definition checks in the semantic
visitor, including concrete instance reanalysis. Once call/operator resolution
selects an exact ordinary GTI declaration, `GTI-S2106` diagnoses a missing body
at the use and relates the declaration. Unused declarations, pure virtual
contracts, registered runtime bindings and compiler intrinsic definitions are
not rejected. Default fragment analysis still resolves bodyless signatures
without promising executable closure. Function items/native callbacks already
require bodies through their structural eligibility rules.

This ordering prevents declaration-order dependence. A new declaration kind may
need registration, source-unit publication, tooling-symbol creation, body
analysis, and finalization—not only a visitor method.

### Body Order And Demand

Stage 8 walks the program's declarations in source order through explicit
frames: the program list, each open namespace body, each active conditional
branch, and each class member list. Every declaration is analysed exactly once,
in its own position; the frames hold no analysis state, and the
declaration-level environment (program scope, namespace path, open class
scopes, declaration-level loan flow) is rebuilt from them whenever they change
under a paused body.

A callee-body fact demanded by this lexical walk is whether a function returns
a moved by-value parameter, which decides what a by-value borrow-carrier result
(an iterator returned by a generic `find`, for
example) borrows from. A consumer of such a fact asks for the body through
`ensureBodyAnalyzed` instead of reading whatever the walk has produced so far.
Other body-dependent facts, such as raw access/effect summaries and staged
constant execution, use their separately described isolated query services:

- when the walk has not reached the callee, the caller's body-local state is
  set aside, the walk advances through every intervening declaration in order,
  analyses the callee in its own position, and the caller resumes. That state
  includes the caller's `constexpr for` expansion frames and budget, so a
  demand from inside an expansion neither consumes nor resets it;
- a compiler-trusted body the pass deferred is analysed in
  its own declaration context;
- a body already in progress (recursion), concrete-instance reanalysis, a
  demand from outside a function body, and a declaration the walk cannot reach
  (a local function, an inactive conditional branch) leave the fact
  unavailable, exactly as a later declaration did before.

Lexical visibility is a property of position, not of analysis time. Each
declaration carries a lexical order. A namespace global declared at or after
the current declaration is invisible to it (`GTI-S2001`), and a `constexpr`
definition or constructor is available to constant evaluation only when it is
declared before the current declaration (`GTI-S2057`), whether or not a demand
has already analysed it. A body analysed early therefore sees exactly what it
would have seen in sequence: the globals and constant definitions that precede
it, including ones that follow its caller. Concrete reanalysis is not
positional. A generic function, constructor or destructor instance, and a
class instance's field initializers and static assertions, are reanalysed
after the primary pass has checked their names in place, so their dependent
constants see every analysed `constexpr` definition and namespace global. The
isolated staged and initializer-effect workers, which hold no declaration
orders, follow the same rule.

`TrustedBodyAnalysis::Deferred` is a test mode of `FrontendOptions` that
analyses compiler-trusted bodies after the application bodies, in reverse
lexical order. The `order` invariant of the slow-tier `gti-corpus` walk
(`tests/corpus/gti_corpus.cpp`) proves that it produces the same diagnostics
as the complete pass over the examples and the standard-library tests;
`tests/ui/declarations/body_analysis_order/` checks fixtures for both orders of the moved-return generic, global
and `constexpr` visibility across a demand, and mutually recursive demands.
`TrustedBodyAnalysis::Reachable` extends that infrastructure for artifact
builds and editor snapshots/completion. Function lookups during body analysis
record demand in a scoped sink. The checker follows calls to a fixed point
and checks each requested body in its original declaration context. Local
initializers in a deferred function inherit its declaration order, including
when an isolated worker asks for the body after the top-level walk.

Artifact consumers can defer ordinary package functions when a verified
source closure and a portable contract match the exact declaration. This
does not grant compiler trust. Declaration registration, entry-file bodies,
other application bodies, virtual and interface instance methods, and package
functions without a matching record stay eager. A package's constexpr functions
and macros are deferred too; a procedural macro's body is demanded only if its
expansion was not kept. The complete policy still
checks every body.

Such a build also does not check the declarations of the toolchain or of a
checked package again: the types, bounds and placement they name
(`declarationChecked`). An instance is checked against the arguments this
program gives it, and what a macro expands to belongs to the code that invoked
it.

Trusted constexpr definitions are deferred
like other trusted bodies and are demanded by the compile-time path that needs
them (see "Compile-Time Body Demand" below). Ordinary static interface
helpers follow the same demand rules as other static functions. Constructors
and destructors stay eager. See "Instance Reuse Across Snapshots" for
bounded reuse of concrete instance analyses.

Concrete generic instantiation may select another primary function body that
nothing analysed demanded, typically a library body reached only through a
dependent call. The semantic visitor completes such a body while HIR runs
(late demand) instead of discarding the analysis:

- HIR asks its `SemanticInstanceProvider` for the body before recording a
  request, and the visitor analyses it in its declaration context through the
  same deferred-body drain, together with every body that analysis demands;
- a concrete instance analysis that consulted a still-pending function is
  analysed again after that function's late demand, so no instance keeps a
  fact the body would have changed. Request finalization never infers
  callable contracts for a pending body, so its own analysis establishes them
  first, as in the pass;
- the batch is then finalized on its own: declaration-fact discovery and
  diagnostics cover exactly the bodies it analysed and the calls, callable
  forwardings, C-thread uses and advisory candidates it recorded, and only the
  source units it extended re-sort their occurrences;
- a late batch only appends records keyed by its own syntax and fills its
  functions' own declaration facts. New symbol identities continue above every
  instance delta's identities (the skipped identities are inert and resolve to
  nothing) and lambda identities above every delta's lambdas, so existing
  deltas, which read through to the base model, stay valid.

Late demand is equivalent to having analysed the bodies in the pass, by the
same order independence the `Deferred` mode proves. Where that argument does
not hold it is not used: a batch that reports an error (invalid primary
analysis never reaches HIR) or analyses a body an initializer's program-effect
closure already consulted marks the request failed, and raw-pointer audits keep
complete analysis. HIR then returns the bodies as explicit semantic requests
and remains invalid; the frontend repeats semantic analysis with a
monotonically growing required-body set, discarding partial HIR before
replacing its immutable base snapshot. At most three such retries precede
conservative complete checking. Metrics report late-demand bodies and time
(semantic time, not HIR time), retries/fallbacks and cumulative semantic/HIR
time. `gti check` retains complete analysis. Artifact raw-pointer
audits run a separate complete diagnostic analysis before the same reachable,
audit-off artifact analysis used without auditing. Strict findings still stop
compilation; successful audit diagnostics are retained, but the audit model
cannot change emitted identities or macro isolation. This deliberately costs
an additional analysis only when an optional audit is requested.
This bounded staging avoids unchecked code generation without
claiming that all generic dependencies are known from declaration-time calls.

#### Compile-Time Body Demand

Constant evaluation, concept and expression requirements, conformance
operations and procedural macros read body-derived facts of the functions they
reach, which may be deferred trusted bodies (#398). Readiness is one table per
body-analysis context, `BodyContext` (`semantic_body_context.h`), keyed by
body kind and id: a body is `Analysed`, `InProgress`, `Deferred` or `HeldBack`
(analysed in an adopted preamble, not yet reached). The request's root
analyzer owns its context; the program-effect worker, which completes bodies
in a private context of its own, owns a fork and hands back what it could not
meet; every other worker shares its creator's. Only an owner changes a state.

- A compile-time path asks `requireBody`. The owner, in the body phase and
  outside instance analysis, makes a pending body final in place (analysing a
  deferred body or reaching a held-back one); anywhere else the need is
  recorded and the facts are unavailable.
- A query or staged evaluation runs as an attempt (`withBodyDemands`). Its
  needs are the ones recorded while it is open, by any analyzer sharing the
  context. Needs include reads of body-derived facts, a staged closure's
  pending primary body, and constexpr callees reached during execution or
  needed to repair an incomplete lowering. For a procedural macro, the owner
  can also request the deferred compiler-trusted definitions selected by
  concrete HIR together, before lowering MIR. This requires a repeatable
  attempt and excludes held-back and in-progress definitions. Each retry
  constructs fresh HIR, and only verified MIR can execute. Looking a function up, for example
  as an overload candidate, is not a need. An attempt with none is clean. A
  resolving attempt restores one
  `AttemptCheckpoint` (diagnostics, constexpr steps and exhaustion,
  requirement-query work, the native-layout mark), completes its needs in
  declaration order and repeats, bounded; otherwise its needs pass to the
  enclosing attempt, or to the request. While a resolving attempt is open a
  sharing worker records a pending body instead of analysing it privately.
  Concrete instance analysis after the body phase (`withLateDemand`) runs on
  the same scope, with late demand and preamble reach as its resolvers.
- Caches stay sound. Staged results and closures are journaled in the open
  attempt and written only when it ends clean; class-assertion outcomes,
  preamble concept proofs, program-effect results and retained instance
  analyses are not recorded when a need arose while computing them. Staged
  result keys count pending constexpr definitions as available, so demanding
  one does not change a key; lowering uses only completed definitions. A
  closure therefore holds the pending callees it reaches as declarations, and
  is reused only while all of them are still pending: an execution with other
  arguments can reach one, and once its body is complete the closure is
  lowered again and replaces the stale one. Otherwise which evaluation ran
  first would decide whether the callee is available.
- A request that still has a need, valid or not, is repeated by the frontend
  with those bodies required, before and after concrete discovery, under the
  late-demand round bound. The trusted-body parity tests assert that the
  example corpus, with and without a preamble, needs no such round. The new
  lifetime check refuses a constant whose code cannot be lowered. If a body
  was missing then, the refusal names it and the request is repeated in the
  same way before the refusal is reported. A repeat has to require a body that
  was not required before. Without one the refusal is the error.
- `FrontendOptions::deferConstexprBodies = false` keeps constexpr definitions
  eager; it exists so tests can compare both on one binary.

Transitional state and scope. This is a first step toward demand-driven
analysis, not a query system:

- Readiness is being consolidated, not yet unified. `BodyContext` is the
  authority for whether a deferred or held-back body's facts may be read in a
  context, and the only state compile-time paths and the request net consult.
  Three older records remain beside it, each with its own role:
  - `deferredBodies` and `deferredBodyIndex` hold a deferred declaration's
    context, which the drain and late demand use to analyse it in place;
  - `analyzedBodies` records which bodies this analyzer has run
    `analyzeFunctionBody` for (`pendingDeferredBody` reads both);
  - `constexprDefinitionsAnalyzed` gates execution of a completed constexpr
    definition.

  The obligation that keeps them consistent is checked under
  `GTI_COMPILER_VALIDATION`: for the context's owner, a tracked body is
  `Deferred` exactly when it is in `deferredBodyIndex` and not in
  `analyzedBodies`. A worker that shares a context but is not its owner may
  hold a private analysis outside resolving attempts. That analysis serves
  only that worker, and the shared table does not record it.
- Attempts record which unavailable bodies a computation needed and keep
  provisional results out of caches. They are not a general dependency graph:
  nothing here tracks dependencies across source edits or invalidates results
  incrementally.
- `BodyKey` is an extension point, not a persistent identity. Bodies are still
  found by AST pointer, and ids are session-local. A stored (pre-analysed)
  state would also need stable identities, serialisation, validity checks and
  a defined per-body semantic record.
- Only analysis scheduling changes. Constant-evaluation semantics and the
  staged MIR evaluator, which executes them, are unchanged.

Text-return relay predeclaration consults the owning class's registered instance
fields for implicit receiver spellings as well as explicit `this` paths.
Parameter names take precedence; static fields/methods do not nominate a
receiver. Text read through a raw pointer's index or `->` nominates nothing,
as a raw dereference does: it is raw memory, not storage of the pointer's
formal, field or local binding. A lexical binding of the predeclaration walk
records its declared type (an `auto` binding the type of the place it copies),
so a local alias of a pointer formal is still recognized as a raw pointer
rather than relaying the formal it was initialized from. This is a candidate contract, not a body-local lifetime proof:
ordinary body lookup and return-borrow validation must confirm the actual
origin, rejecting local shadowing and unrelated borrowed call results. HIR/MIR
and the LSP consume the same validated receiver/argument summary.

A virtual call's text result is its root's contract. An override's summary is
its root's summary in the override's own instance of the root's class, whose
signature is the override's: a generic root whose result its instance makes
text is summarized with those types. MIR's dispatch table verification
requires the two to agree, and body analysis validates the override's returns
against that summary, so an override of a root that relays nothing returns
ownerless text, and an override of a root relaying a parameter relays it or
returns ownerless text. Predeclaration finds a member call's receiver type
through formals, fields and the declared results of the accessors that reach
it (accessors differing only in receiver access agree). A virtual method whose
root has no body, or whose root's returns in the receiver's instance have no
dependency, then nominates no relay, rather than the receiver-rooted candidate
an unknown member call takes. A generic method whose result type becomes text
in an instance relays at each member or operator call as that instance's own
analysis derives, so the call's borrow facts equal the instance summary MIR
checks them against. `classifyExpression` gives an overloaded operator's text
result the owner its relay summary names, as it does a call's: the result is
owner dependent unless the relayed operand, or the receiver field a field
relay reads, holds ownerless text, so the binding retains the loan
`operatorBorrowSource` names.

`recordRetainedBorrow` gives a reference of a base or interface type to a
borrowed carrier the same shell `Reference` loan, with the carrier's `Stored`
loan as its stored dependency, that a reference of the carrier's own type gets,
whether it binds the carrier or the result of a call relaying it.

Pre-body constructor summaries resolve nested classes, payload enums, namespace
aliases and callable contracts in the constructor's defining source, class and
namespace context. They use the same requester-visible declaration indexes as
ordinary lookup. Private homonyms in unrelated modules cannot select a different
stored origin or ownerless-text contract; scoped context restoration also keeps
recursive summaries and later caller analysis independent of import order.

`ownerlessTextConstructorInputs`, the pre-body input facts read at each
construction, include a base initializer that passes a formal to a base
constructor storing that parameter. MIR applies the base constructor's
receiver summary to the derived value. A caller can therefore use a view in
an inherited field for the lifetime of the original owner.

`FunctionInfo::completeReturnBorrow` is a separate complete result contract,
not an inferred owner for an empty alternative. The current dependency-free
enum slice collects every structurally reachable explicit return and demands
callee bodies before transporting their facts. Concrete generic result queries
reuse ordinary instance analysis in isolated workers keyed by declaration and
exact owner/type/value arguments. During a synchronous query the caller pauses.
The worker reads the caller's current model through the usual instance delta,
including when that model is itself a delta. Writes and borrow tables stay
local. Function lookups still record late body demands. Namespace indexes
detach on the first edit. When the caller, its namespace bindings and the
worker share an exact catalog seal, they already share the same frozen
overload records. Other snapshots rebind the namespace callables as usual.
The worker and its delta die before the caller
resumes, and only the normalized result enters the summary table. Workers
retained across calls, such as staged constant evaluators, own their snapshots.

Recursive or unavailable evidence stays
unknown; a callable with no normal return does not obtain a vacuous empty
contract. The synthetic residual return of a prefix `?` contributes its
selected constructor or `std::from` call's complete set, with no input
dependency and its result alternatives as guards; only a conversion without
a complete return contract leaves `bodyFlow.unknownImplicitResultReturn` set. Explicit
unknown entries shadow base-model facts during concrete reanalysis. These
contracts carry typed alternative inventories and declaration-relative mappings,
never callee-local loan/place IDs. Guarded nonempty mappings remain a separate
completion step with ordinary lifetime/escape obligations unchanged.

A mapping's `BorrowedFieldOrigin` is an argument, the receiver, or static
storage (`Global`, naming the storage symbol in `globalRoot`). A free or static
function's return origin is `Global` when every dependency names the same
global path. A global dependency lives in the shared loan-flow place domain, as
`BorrowOriginPlace` loans do; a snapshot-only domain would make it may-alias
every local. A mapping may name caller storage that contains the referent
(an accessor receiver, an owned element buffer, or an owning handle's checked
pointee) when that storage is reached without a stored reference and stores
none itself. A reference returned by an ordinary call reborrows its declared
origin: construction instantiation unwraps plain `Argument`/`Receiver`
reborrows to the caller's place. A local carrier's `StoredValue` loan relays its
external referent to an escaping return, but the chain must still reach
caller-owned entry authority, and `isParameterDerivedBorrow` accepts a complete
scalar set rooted at the parameter. A consuming method on a fresh or moved
carrier production uses the production's own access, as a fresh-temporary
receiver does, so consuming a read-only carrier claims no exclusive access to
its owners.

Generic type defaults retain their resolved semantic type during registration.
Name lookup and arity are checked there. Closed constraint applications in
class, enum and function defaults are validated at the declaration's lexical
position after class members and concept predicates are available, including
unused defaults. Constraints on open type arguments wait for substitution.
Selecting
an omitted argument substitutes the earlier arguments, then checks nested class
constraints and the defaulted parameter's constraint. An explicit argument
bypasses the unused default. Ordinary symbolic fields do not enter this context.
HIR and tooling consume the already selected, validated type rather than asking
the native compiler to instantiate or reject a default.

`FunctionInfo::ownedPointeeProjection` is separate from ordinary return-borrow
origins. It identifies a bounded transparent accessor whose entire body returns
the declaration-bound private unique-owner borrow of one direct receiver field.
The field identity, private owner type, returned pointee type, and read/mutable
access must agree; static, virtual, effectful, parameterized, inherited-field,
and ordinary reference-forwarding methods receive no such summary. Concrete
reanalysis substitutes the field type before publishing this fact. It is not
inferred from a public wrapper name and does not itself authorize moving through
a reference. HIR preserves the summary and MIR checks it against the actual
accessor body before any consumer may rely on it.

Immediate moved invocation inside consuming `this` may use the mutable form
of this proof. `ResolvedCallInfo::retainedReceiverOwner` identifies the exact
accessor receiver expression, restricted to a writable field-only This path.
Availability consumes that owner wrapper, while execution still uses the
accessor's returned loan. This does not authorize extracting a pointee or
moving through an ordinary reference, and it does not bypass existing aliases.
Concrete HIR maps the retained owner to its already-lowered value identity;
MIR keeps the separate executable referent and lifetime owner.

Class-scoped type aliases use that staged boundary deliberately. Registration
walks active conditional members while tracking access labels and records the
owner declaration before alias targets are resolved. Once primary class IDs
exist, resolution binds each alias to its direct owner, enters the owner's
generic-parameter scope, resolves the transparent target, and installs a
separate type-member map. Constraint checks on these alias targets defer until
the class member and lifecycle inventory is complete; every resolved target is
then validated before catalog sealing, even if the alias is never used. This
separates exact type registration from structural constraint validity without
changing alias identity or making constraints optional.
Value and callable collection consults that map for
same-owner name collisions but does not turn aliases into storage members or
inherit them with base value/function members. Type lookup, concrete generic
reanalysis, and tooling all consume the same resolved target. Type lookup
through a concrete type alias substitutes the containing specialization
at every member step, preserving access checks on the qualifier chain and
source identities for both qualifiers and selected members. Written specialized
type qualifiers use `TypeRef::qualifiedOwner` to retain each segment's generic
arguments (`Box<T>::nested::value_type`), rather than appending them to the final
alias. The ordinary class selection and substitution path resolves each owner;
the same direct-member alias lookup serves concrete aliases and written generic
owners, including staged dependency resolution before member maps are complete.
Owner constraints, source visibility, private qualifiers, and alias access are
validated before a resolved type reaches HIR. Lowered-program
rows retain the source declaration so the C++ backend can emit the alias in its
owning class; no HIR or MIR instruction is introduced because an alias has no
runtime effect.

## Compile-Time Iteration And Reflection

Trusted computed-type identities belong to the sealed `SemanticCatalog`, not
to an individual analysis visitor. Macro probes, expression-requirement probes,
constant-evaluation workers and body-effect workers inherit the same registry
with their catalog snapshot. Speculation does not lose metadata-list reduction
or publish changes back to the caller's declaration environment.

`constexpr for` is expanded by semantic analysis and is gone afterwards.
`visitConstexprForStmt` analyzes the sequence expression, requires a class
type with one type-pack argument list (`compileTimeSequenceElements`), and
defers when the cardinality or element storage remains symbolic, using the same
deferral marks as a dependent `if constexpr`. A fixed list of empty,
constexpr-default-constructible descriptor classes can expand while the types
they describe are still open. Otherwise it clones the body
once per element with `cloneStmt` (`ast_clone.cpp`), builds the element
binding `[constexpr] auto name = <element>()`, wraps both in a block and
analyzes the block. Every copy's tokens carry an expansion id
(`Token::expansion`), which is part of the declaration-symbol key
(`DeclarationKey`, `SymbolRecord::expansion`), so the declarations of one copy
have identities distinct from the original's and from other copies' while
uses of outer declarations keep theirs. The generated element initializer is
bound to a default construction of the element by `visitCallExpr`. The
expansion is recorded on the statement (`recordConstexprForExpansion`;
`nullopt` means deferred) and the copies are owned by the model
(`adoptExpansionArena`) because HIR and instance deltas point into them. HIR
lowers the recorded blocks as a `CompileTimeBranch`, exactly like a selected
`if constexpr` branch, so MIR and the backend see ordinary statements.

The trusted `std/meta` unit binds two kinds of declaration. Functions in
`gti_internal` (`meta_field_count`, `meta_field_name`, `meta_field_is_public`,
`meta_type_name`, `meta_type_kind`) are intrinsics bound by unit and name
(`trustedIntrinsicKind`); `analyzeMetaIntrinsicCall` records the call and,
when its generic arguments are concrete, the answer as a program constant with
a substitution, so the call never executes; `metaIntrinsicConstant` gives the
constexpr interpreter the same answer under its substitution. Classes carry
`@compiler_type("<binding>")` (`ClassInfo::compilerType`): `meta_list`,
`meta_field` and `meta_type` are ordinary classes the compiler must be able
to name, and `meta_field_list` and `meta_field_type` are computed types that
`rewriteCompilerType` rewrites in `selectExactClassSpecialization`, the
canonicalization point both `typeOf` and `substituteType` pass through, as
soon as their arguments are concrete.

Method/parameter/return metadata can also reduce for an open class with a fixed
declaration inventory. Alternate class definitions, possible exact
specializations, unresolved bases, conversion names with dependent targets and
unexpanded parameter packs retain their deferred boundary. Known type identity,
outer categories and reference/pointer access distinctions can establish a
symbolic equality result; unrelated type parameters do not establish inequality.
For `std::meta::method<T, I>.invoke`, `visitCallExpr` first checks the trusted
compiler-type identity, then `analyzeMetaMethodInvoke` obtains the indexed
declaration from the canonical class inventory. It aliases the source call to
an ordinary member call with that declaration as its sole callable candidate.
The alias is analyzed before the written runtime inputs so consuming receivers
are not analyzed twice. An effectful descriptor is an already checked source
prelude of the alias; HIR preserves it with ordinary sequenced inputs and the
enclosing full-expression lifetime, without repeating its ownership effects.
Only inert ordinary descriptor reads and trusted empty default construction are
elided; arrow access, thread-local or foreign storage and resolved conversions
retain evaluation. Source-call borrow facts map the checked alias's receiver/argument origin back
to the written argument positions. Alias wrappers
reuse the checked operation's failure, raw-result and reference-prefix facts;
they publish no second invocation or owning temporary. Temporary consumption
follows the alias to the actual producer. HIR follows the alias; its ordinary
call plan and verified MIR call retain virtual dispatch,
ownership effects, cleanup and failure behavior. The metaobject has no
runtime dispatch representation. Static and operator shapes need distinct
checked call geometry and currently fail in semantics.

The metadata queries above are semantic constant kernels. Source predicates
still execute through the existing staged verified-MIR path; no AST execution
rule is added.
Expression requirements may retain a proven true result with open arguments;
failure to prove a symbolic query remains deferred, not a false constant.
Each request memoizes at most 1024 positive, closed primitive-expression proofs
by query identity and exact parameter/result types (including reference access).
Only unary/binary operations on the query's own bindings qualify. Ordinary
semantic analysis establishes the first proof; calls, nominal or symbolic types,
macro queries, borrowed results and iteration are excluded. The cache is cleared
on request reset and does not publish speculative flow or declaration facts.

When a lambda omits its result annotation, the parser anchors the result at
the opening brace. Cloning and compiled template replay preserve that token.
Body analysis starts with an unknown result and checks each return without
a contextual destination, so the first return cannot convert a later one.
The enclosing return context is restored after a nested body. The resulting
`LambdaInfo` records the same concrete signature and ownership facts as an
annotated lambda. A dependent compile-time branch can defer this signature
until instantiation. Local and capture symbols then carry the existing
instance-dependent marker while the symbolic scope retains the callable
shape. A directly returned lambda expression supplies its own concrete
type when the environment is movable and passes structural borrow-capacity
and owned callable checks. Only stored captures participate in those checks.
The callable signature may itself take a reference. Other closure-bearing
results still require a checked transport contract. HIR, MIR and LLVM use
the existing callable paths, with ordinary value return and cleanup, no
implicit type erasure or new allocation.

The trusted `meta_callable_signature` projection uses the checked callable
type for the result and ordered parameters. For a closure only the invocation
capability comes from its lambda record. Captures and enclosing generic
arguments never become parameters. Semantic substitution and HIR comparison
of substituted declarations share this projection. The result uses existing
function-signature metadata, with no runtime instruction, allocation or
additional package body fact. Callable access, foreign-call safety and
borrow origins remain properties of the selected call.

`meta_callable_return_type` projects the exact logical result already recorded
on a function item, native function pointer, function signature or lambda.
Open generic projections retain declaration-bound `ComputedTypeProjectionKind`
metadata in the semantic and lowered class inventories. Native callable
templates replay that projection when checking their signature against the
concrete MIR instance; a mismatch still rejects representation. Their native
carriers expose the MIR logical result as type metadata, never infer it from a
C++ invocation whose ABI may instead return a failure status or use an output
parameter. Native function pointers have no GTI metadata carrier; their
projections are
resolved from exact instance substitutions, not deduced from the C signature
(whose pointer return representation can differ from GTI's logical result).
No new runtime intrinsic or storage is involved. Confined-callable
escape analysis distinguishes a projection operand from stored callable state;
ordinary concrete reference origins and escape checks remain authoritative.
A contracted reference projection is checked as its resolved reference type;
references in the query's callable metadata are not nested stored references.
Deferred generic call records defer return-origin proof only while no resolved
function or lambda call exists. Concrete lambda instantiation must prove the
declared origin, including rejecting a different reference argument.

`field.get(owner)` and `get_mut` on a `meta_field` value are intercepted in
`visitCallExpr` (`analyzeMetaFieldAccess`): semantics synthesizes the
projection `owner.<field>` as an expression owned by the model, analyzes it in
the caller's context, and records it as the call's alias
(`recordExpressionAlias`). Classification, place walking (`semanticPlace`),
HIR lowering and the HIR source-alias table (`HirBody::sourceAliases`) follow
the alias, so every access, borrow and lowering rule is the direct access's.
The call keeps a `ResolvedCallInfo` with the `MetaFieldGet`/`MetaFieldGetMut`
kind for passes that read the call shape; it has no borrow origin because it
is the place itself. While the synthesized projection is analysed
(`analyzingReflectedFieldAccess`), the member-access privacy check admits
private fields of a `[[reflect_private]]` owner (`ClassInfo::reflectPrivate`);
the lowered class record carries the same flag so the C++ representation
emits every member public, since GTI access control is already enforced here.

Declared attributes are parsed by `bracketAttributedDeclaration` into
`DeclarationAttribute` (name path, argument list, optional designators) on
`VariableDecl` and `ClassDecl`; a qualified name after `[[` distinguishes
them from compiler attributes, which `registerClassAttributes` extends with
`attribute` and `reflect_private` (`ClassInfo::attributeType`,
`reflectPrivate`). They are evaluated once per declaration by
`analyzeDeclarationAttributes`, which runs at the start of the body phase,
before any body can query them: in the owner's declaration context it
resolves the attribute type, checks it is an eligible struct, analyses each
argument with `analyzeInitializer` against the field type, evaluates it with
the constexpr interpreter, converts it with `convertConstantToType`, fills
omitted fields from literal declaration defaults, and records the resulting
object constant (`ResolvedDeclarationAttribute`, keyed by the declaration in
`SemanticModel::declarationAttributes`, base-fallback aware). Attribute
queries are folded intrinsics like the field queries, described by one shape
table (`metaQueryShape`: leading type arguments, trailing `uint64_t` indices,
result type) that `analyzeMetaIntrinsicCall`, `metaIntrinsicConstant` and
`metaQueryConstant` share; enumerator, payload, base and argument queries use
the same table (`metaEnumeratorFacts` reads `enumTypeFor`, so generic enum
instances are substituted), and `meta_type_trait<T, N>` carries the boolean
traits. Payload-enum and generic-instance queries inspect canonical declaration
metadata; the lifecycle, relocation, transfer/share and scalar-classification
selectors delegate the ordinary `satisfiesAtomicConstraint` rules. The private
`semantic_reflection_traits.h` selector mapping is also consumed when a
constraint transports an established type fact into an open generic body;
public wrapper spellings never establish facts. The two-subject
`meta_type_relation<T, U, N>` query shares the same shape/constant service for
exact type identity and exact integral-enum underlying representation; the
latter reuses the ordinary structural `EnumUnderlying` rule. These queries
fold through the existing constant-substitution path and add no separate
constant interpreter or executable reflection operation.

The category query can fold a known outer nominal/array/reference/pointer
shape even when nested arguments remain open, because those arguments cannot
change that category. Bare type/pack parameters and deferred compiler-computed
type projections remain dependent. Both direct analysis and constant execution
use the same `metaQueryConstant` answer; partial kind knowledge does not infer
layout, lifecycle eligibility or the contents of a generic argument.

An early namespace-function declaration index belongs to the same request-local
`SemanticCatalog`, including its sealed shape and snapshot/copy contract. It
exists because concepts are resolved before ordinary callable registration.
Proof discovery follows only a unique visible, safe, no-value-argument
`constexpr bool` source wrapper whose single return expression is another such
call, terminating at an identity-bound reflection fact query. Namespace aliases
and declaration visibility use the ordinary lookup policy; wrapper arguments
are resolved in the caller, then declaration lookup hides the caller's generic
and class scopes. Cycles, ambiguity and opaque computations supply no implied
type fact. This index never selects executable calls or interprets an arbitrary
predicate; concrete predicate validation and constant execution remain the
ordinary semantic/constexpr path.
For implication, a trusted `meta_type_relation` leaf retains the selector,
both substituted subjects in order and its polarity. An exact match proves
that leaf across distinct source expressions. It adds no operation or
substitution to the open body's environment.
Unary fact sets are closed over semantic implications before disjunctions are
intersected, both while registering concepts and while checking active
requirements. This retains common guarantees of distinct primitive categories
without treating either alternative as mandatory. Boolean, complete-object
layout and absence of stored checked borrows are individual reflection facts;
source storage concepts compose them. An independent-object operation requires
both layout and borrow-free evidence; copyability alone supplies neither.
`field_attributes`, `type_attributes`, `enumerator_list`, `payload_list`,
`payload_type`, `base_list` and `argument_list` are further computed
compiler types rewritten by `rewriteCompilerType`.

`attribute<A>()` is intercepted like `get` (`analyzeMetaAttributeAccess`):
the call records the attribute's object constant, which the interpreter uses
directly, and is aliased to a synthesized designated construction of `A` from
clones of the application's own arguments, so a run-time use of the whole
object is an ordinary struct construction. `visitGetExpr` folds a member read
of that result (`foldAttributeMemberRead`): the read is aliased to a literal
of the field's type (`constantLiteralExpression`: string, bool, character,
float, a typed integer conversion, or an enumerator path) and recorded as a
constant, so the constructed object is never materialised for it. The
`std::meta::reflectable` concept is source-defined through `is_reflectable<T>()`.
The predicate transports `GenericConstraintKind::Reflectable`, whose answer
still belongs to `isReflectableType`; there is no separate private concept
binding.

A direct-initialized class temporary consumed by a projection (the alias
above, `return {.x = 1}` consumers and the like) is a fresh SSA value that
MIR lowering now materialises before rooting a place at it
(`emitPlaceDependencies` treats `HirValueKind::DirectInitializer` like a
call); previously only call-like producers were emitted there.

Reflected field access checks its owner argument against the described owner
(`isSameOrDerivedClass`, following the public base chain) before aliasing,
and keeps a receiver with effects: when the metaobject expression is not a
binding, a literal, a projection of one or a default construction of a
compiler type (`isEffectFreeMetaReceiver`), the alias is the grouped comma
`(receiver, owner.field)` so the receiver runs once, before the owner, and the
projection stays the place (`semanticPlace` and `classifyExpression` follow a
comma to its right operand; MIR lowering already did).

Structural construction (`std::meta::construct`) is library recursion over
the field list with the compiler-private `meta_construct<T>(values...)` at
the base. Since a GTI call can only extend a parameter pack at its front, the
library prepends each produced value and the compiler selects a second
generated constructor, `ClassInfo::reversedDesignatedConstructor`, whose
parameters are a leading `bool` tag and the fields in reverse order while its
initializers stay in declaration order (`registerDesignatedConstructors`
generates both; the tag keeps the two signatures distinct for a single field
or a palindromic type sequence).
`analyzeMetaConstructCall` resolves the call through
`analyzeConstructorCall` with `selectingDesignatedConstructor` set, so the
generated constructor is the only candidate and ordinary argument, ownership
and rollback rules apply; the call then carries a `ResolvedConstructionInfo`
and HIR lowers it as a construction (a resolved construction's callee is never
lowered as a runtime value). A type-name call whose computed type rewrites to
a scalar (`std::meta::field_type<T, I>(value)`) is aliased to the
`Conversion` that scalar's keyword spells, and is deferred while the computed
type is still open.

Callable and location queries reuse the query shape table:
`metaMethodDeclarations` orders a class's `FunctionDecl` members (active
conditional branches included), `metaMethodFacts`/`metaConstructorFacts`
substitute the instance's arguments into parameter and return types, and
`metaDeclarationLine`/`metaDeclarationFile` read the declaration tokens and
the source graph. The computed types `method_list`, `operator_list`,
`parameter_list`, `parameter_type`, `return_type`, `constructor_list`,
`constructor_parameter_list`, `constructor_parameter_type`, `list_first` and
`list_rest` are rewritten like the field computed types.
`MetaTypePrimaryName` folds the primary's qualified name without arguments.
`MetaFieldHasDefault` folds whether the field's `VariableDecl` carries an
initializer, and `field<T, I>().default_value()` (`analyzeMetaFieldDefault`,
intrinsic `MetaFieldDefault`) aliases the call to a clone of that initializer
analysed under the field's type, exactly like `attribute<A>()` aliases to a
synthesized construction; the open form is deferred to concrete reanalysis.

A reflection client dispatches on an open parameter with `if constexpr`, so
the symbolic primary defers the branch (`recordConstexprBranch` with no
selection) and only concrete reanalysis analyzes the statements inside it.
Such statements have no primary semantic record; HIR verification
(`verifyHirProgramPlans`) collects the statements under a `CompileTimeBranch`
whose source the primary deferred and verifies a range iteration there on the
instance's own concrete types, structure, loans and strategy instead of
comparing it with a primary plan.

## Request Sessions

Function-signature syntax has a distinct `TypeRef` shape and resolves to
`SemanticType::FunctionSignature`, with the result followed by ordered parameter
types plus `signatureReceiver` (`ReadOnly`, `Mutable`, or `Consuming`). The AST
retains the written `mut`/`&&` token and source span. Generic substitution,
canonical equality, overload-signature comparison, type printing, and alias
resolution use that structural type. Signature components do not introduce
stored borrows into an enclosing generic argument. `GTI-S2093` rejects non-value
components and attempts to use a signature as storage. Native callback types
retain their separate ABI contract. Signatures have no value lifecycle traits.
The lowered C++ representation emits the signature as a type, and MIR rejects
bare signatures in executable values, places, and declared fields.
Exact function-generic deduction traverses signature components using the
ordinary structural inference path, including `void` result metadata and
paired reference layers. It requires exact receiver-qualifier agreement;
capability satisfaction is not a conversion between signature metadata types.
Generic arguments and defaults no longer reject
`void` categorically; concrete object-position validation and constraints own
those restrictions. Class-instance reanalysis also validates alias targets in
the concrete owner scope so a dependent signature parameter or array element
cannot become `void` unnoticed. Exact deduction also matches a final symbolic
`TypePack` against the ordered tail of a signature or nominal argument list.
Diagnostic and speculative inference share this matcher. Empty tails are
concrete empty packs, while symbolic forwarding retains the source pack's
identity. Repeated and explicitly supplied deductions must agree. A generic
type pack need not introduce a named value parameter when a formal metadata
pattern binds it; concrete instances still retain one flat generic argument
list for reanalysis, constraints, and HIR identity. This pack matcher does not
rank overloads or select patterned class definitions; the separate exact
pattern/receiver-family selector described below owns that decision.

Headerless signature-first patterned-primary syntax is retained separately in
`ClassDecl::genericArgumentPatterns()`. It is not flattened into AST generic
parameter declarations and is not an exact specialization. Registration derives
binders from bare unqualified type leaves; repeated names share an identity.
Pattern resolution publishes canonical semantic shapes and a type-argument
projection for each binder. Class identity retains its public argument list:
`Callback<int(bool)>` has one signature argument, not two flat arguments.
Semantic admission and concrete reanalysis require exact agreement after
substitution, including fixed components, repeated names, and empty pack tails.
HIR and lowered representation consume the resolved projections; they do not
declare binders or select among patterns. The lowered seal includes both shapes
and paths, and verification rejects invalid paths and forged projections.
A single-signature name can group disjoint receiver-qualified definitions in
the semantic catalog. The first registered ID owns the family inventory; each
definition retains a distinct ID, generic binders, members, and member aliases.
Selection uses the exact signature qualifier before pattern admission and
repeats after substitution. Registration rejects duplicate qualifiers, mixed
declaration kinds, ordinary-primary overlap, and foreign-package extensions.
Use-site admission preserves source-unit visibility. Member aliases are indexed
by their owning declaration rather than a shared family spelling, including
during alias dependency resolution. Exact concrete specialization keys use the
selected definition's ID and public arguments. HIR, MIR, backend representation,
and language queries consume that selection without selecting a family again.
There is no pattern ranking. `L-CALL-02` records the delivered source-defined
owning wrapper clients and their supported boundaries.

Class type packs reuse the generic parameter identity and `TypePack`
substitution representation. `TypeRef::packExpansion` distinguishes a type-list
expansion from a named value pack. Semantic resolution flattens concrete packs
into canonical class/signature arguments, including an empty list; HIR and
detached representation substitution preserve the same ordered identity.
Reference arguments in nominal metadata do not themselves create borrowed
state: lifecycle traits still derive from actual fields and bases. Concrete
storage and reference-referent validation remain frontend responsibilities.
There is no public-library-name recognition or backend-selected expansion rule.

A named `Args&...` or `mut Args&...` parameter stores an abstract
`Reference<TypePack>` signature. Concrete substitution distributes the access
mode over each object element, producing `TypePack<Reference<T>...>`; ordinary
by-value packs remain distinct. Function, method and constructor inference bind
the object elements, while explicit reference element arguments are rejected
instead of applying reference collapsing. A body binds the grouped concrete
pack, not a reference to the group. Forwarding and folds retain each element's
origin and access: mutable elements may be reborrowed read-only, but read-only
elements cannot acquire exclusive access. Named move-only values are observed
without copying; multiple read-only aliases are permitted and exclusive alias
conflicts use ordinary call checking. The first slice confines reference packs
to invocations with non-borrowed results. Exact fresh read-only arguments use
the same full-expression materialization and failure cleanup as fixed reference
parameters, including ordinary source constructors whose result carries no
borrow. Mutable arguments always require a mutable source place.

Named method packs can bind the enclosing class's final generic pack by its
resolved identity. Declaration signatures retain symbolic `TypePack` metadata;
class substitution preserves that identity through symbolic base forwarding.
Method selection groups the owner's prescribed concrete list by source argument
expression and reuses exact argument and ownership checks, including forwarding
and `operator()`. It does not infer owner arguments from the call. Concrete
lexical pack scopes retain the declaring name/ID independently of a substituted
pack's canonical type identity. Signature-pattern forwarding does not rewrite
that type identity to impersonate the receiving declaration, and a nearer
non-pack generic shadows the enclosing pack normally. Concrete field reanalysis
also runs for zero-element owner packs, preserving the same canonical selected
field types as their constructor schedules. Concrete class reanalysis validates
member pack object positions even for uncalled
methods. Empty owner packs still trigger concrete method reanalysis. HIR
instance signatures flatten concrete packs independently of discovery path,
while body bindings retain source pack identity for cleanup and forwarding.
Each mutable-reference pack element has its own semantic entry loan, identified
by the formal pack binding and constant element index. Whole-pack forwarding
preserves the element origin and requested reference access rather than borrowing
the grouped binding. These elements cannot be named independently or escape through a pack
expression; the entry capabilities last for the invocation. HIR and MIR retain
the projected identities and end the loans on normal and failure exits.
Concrete by-value pack elements that carry reference fields likewise retain
separate `StoredValue` entry loans. Their identities include the formal binding,
constant element index and each resolved reference-field path/access mode.
Expanded call arguments preserve that element path, even when several elements
have the same type. Generic reanalysis forwards these exact dependencies rather
than treating the grouped binding as a referent or dropping its other origins.

One call to either public `SemanticVisitor::check` overload owns one complete
semantic request session. `SemanticVisitor::Impl::RequestSessionState` owns one
private `SemanticCatalog`, one published `SemanticModel`, diagnostics,
substitutions, contextual state, program effects, and the body-scoped
`ConstexprInterpreter`, `LoanFlowState`, `BodyFlowState`, and `ValueFlowState`. Both program and
standalone-expression analysis enter through the same `resetRequestState`
operation before publishing any result.

Registration mutates `SemanticCatalog` in the ordered prepasses above. It owns
namespace and visibility indexes, aliases, concepts, classes, enums,
inheritance/member tables, exact specializations, native declarations, generic
parameter identities, trusted compiler-type declaration identities, and one
stable `CallableDeclaration` per source function. The compiler-type registry
travels with every catalog copy/snapshot and is cleared with each new request;
isolated effect, constexpr and speculative workers must not reconstruct these
identities from public names or inherit them from a previous request.
`FunctionInfo` publication is one explicit projection from that
record. Overload resolution copies only a bounded `CallableCandidate` view for
type substitution, receiver/access, dispatch, borrow-result, and viability
state. The catalog is sealed before body visitation; body namespace value state
is a `ValueFlowState` copy, constexpr binding values remain model/body facts,
and a seal-shape assertion guards body and concrete-instance analysis against
catalog insertion or identity drift.

Each primary class records whether it has any exact specializations. A lookup
with no alternatives can keep its existing identity without scanning unrelated
classes. For constructor lookups, each model indexes constructor syntax by its
declaring class. Replacing lifecycle facts rebuilds that owner's entries.
A copy resolves the constructor in its own lifecycle, and an instance delta
checks its local entries before reading the base.

The selected target, source-graph pointer, tooling-occurrence mode, and metrics
sink are visitor configuration and remain outside the session. Reusing a
visitor therefore preserves configuration but cannot preserve names, compiler
IDs, AST pointers, flow facts, diagnostics, or return/expression context from a
previous check. Concrete-instance analysis still operates against the current
snapshot; it does not establish an unrelated public request.

The compiled units do not partition or copy session state. Every method is a
member of the same `SemanticVisitor::Impl`, and every unit includes only the
private declaration/state contract. Deduced-return helpers and templates stay
with that contract because their definitions must remain visible; algorithms
with a concrete signature compile out of line under their owning
responsibility. A static boundary keeps the private header as the sole direct
consumer of `semantic_analyzer.h` inside this implementation and rejects a
second facade or analyzer-state definition.

Borrow-summary publication builds one `FunctionId`-to-candidate index during
registration and updates the catalog declaration plus only the candidate views
for that resolved function. It does not rescan every namespace/member overload
table once per function. The index is request-local and contains no durable or
process-global identity.

Pre-body stored-field summaries compose unambiguous exact-result factory calls
and same-type construction/grouping wrappers field by field. Each result field
retains its source parameter or receiver projection and its own shared or
exclusive access; a mixed result is not flattened to its first parameter.
Recursive, ambiguous, and unresolved generic-call paths remain conservative.
This declaration inference only proposes a contract: selected call analysis and
return-body validation independently check every actual owner, field, access
permission, and permitted escape. The direct-initialization rule does not grant
new borrowing or escape authority.

Mutable field groups are source-only declaration containers. Member collection
recurses through the active group items with the surrounding access state,
registering every child as an ordinary mutable direct field in textual order.
The semantic model records no group symbol. Its retained origin is used only to
attach related information when an existing field/access restriction is
triggered by inherited group mutability. Mutable stored-reference fields are
supported under their ordinary exact binding and exclusive-loan rules.

Static assertions are analyzed as compile-time obligations rather than body
operations. The semantic model records `Passed`, `Failed`, or `Deferred` by AST
identity. Non-dependent exact-`bool` conditions use the existing bounded
constexpr evaluator immediately. A condition that refers to an enclosing
symbolic generic type or value parameter is deferred, then reanalyzed under the
canonical concrete class/function/method/constructor substitution. Concrete
instance tracking deduplicates evaluation and preserves the first requiring
source span for related diagnostics; independent assertions in generic source
still run during symbolic analysis.

Declaration registration order is separate from runtime evaluation order.
[Execution Section 4.2](../language/execution.md#42-evaluation-order) now fixes
strict left-to-right expressions, full-expression boundaries, and a lexical
dependency-first program-initialization walk. Semantics now selects the AST
roots of each full expression, including separate loop-condition/increment and
constructor-initializer groups. HIR maps those roots to concrete identities; it
does not rediscover endpoints from lowered statement kinds.

Semantics additionally owns one immutable `ProgramInitializationPlan`. It
visits configured prelude roots in their preserved order and then the entry
unit, follows explicit import edges in lexical dependency-first order with
first-visit deduplication, and excludes inactive compile-time branches. Namespace
globals and non-generic static fields then enter the plan in source order. Each
storage step has an explicit `DataOnly` or `Initializer` role: implicit zero
initialization and exactly materializable `constexpr` data are data-only, while
an executable source initializer owns an initializer step. Ordinary generic
class static fields remain rejected; they do not have a separate implemented
per-instance storage plan. The admitted collection-protocol static hooks are
functions, not generic program storage.

A use of later program storage is permitted only when the frontend records an
exact representable constant substitution for that expression. Reads, writes,
address or reference formation, borrows, and reference-boundary arguments are
storage accesses even when the declaration is `constexpr`. The analyzer closes
each executable initializer's effects over exact calls, constructors,
destructors, field/base initialization, and cleanup. An ordinary bodyless GTI
declaration, open generic cleanup shape, or other missing summary is unknown;
`GTI-S2068` rejects a later-storage access or unknown transitive effect before
HIR. This proof does not infer safety from a backend or from `findConstant()`.

Closed generic calls use request-local concrete effect queries keyed by the
declaration, concrete owner, and type/value substitutions. A reused isolated
semantic instance worker closes the queries that the plan's initializer and
cleanup roots reach, because initialization and cleanup validation are their
only readers. Calls from other bodies are not roots: MIR verifies their
persistent-storage borrows, and HIR analyses their concrete instances when it
reaches them. Merely
registering a query in a speculative cache is not a root; discarded
`if constexpr` arms do not contribute effects. Nongeneric bridge
calls retain their graph edges, and source constructor/destructor/field effects
use the same exact instance identity. Query expansion is bounded by 64 generic
ancestry steps and the configured `generic-instances` budget (32,768 by default), with located `GTI-S2105`
diagnostics. Exhaustion leaves an uncertified exact query, not an empty summary;
ordinary discovery owns its canonical diagnostic when it independently reaches
the limit, and retained query errors otherwise gate the exact provider result.
Failed required constants have no executable initializer and are excluded from
effect-root selection without suppressing independent executable obligations.
Open substitutions, dynamic dispatch, and protocol/combinator paths
without exact selected generic arguments remain conservatively unknown.

Instance-local effect owners are exported under the selecting query and local
owner identity. Borrow-check targets, failure conditions, and graph edges use
the same mapping, preserving cycles and conditional cleanup without mixing
specializations that reuse a lambda or default-argument source identity. A
primary symbolic pack fold retains its dependent storage obligation for concrete
reanalysis; this does not waive an unresolved effect in a selected instance.
Ordinary name, type, access and unsafe-call checks still apply to the primary.

Effect-query analysis does not replace ordinary concrete-instance diagnostic
publication. An invalid selected body is a distinct, non-certified outcome:
its exact instance key and source errors are retained, rather than treating it
as an empty effect summary or a genuinely open call. The ordinary instance
provider supplies the diagnostics to HIR's existing instantiation-context and
library-reanchoring path. If later analysis unexpectedly succeeds, the retained
errors still prevent that exact instance from being admitted without a resolved
proof. This admission check also applies to the isolated provider used by staged
constant evaluation: its results are checked against the requesting analysis's
exact failed-instance keys without sharing mutable effect-graph state. Missing
or open effects remain unknown and retain their normal rejection.

The isolated effect worker preserves the ordinary pending trusted-body context
and uses the existing late-demand mechanism before certifying a result. Each
concrete attempt has a separate effect/check journal: a provisional attempt is
discarded, while successfully finalized primary-body facts remain available.
A nonconverged batch forwards its exact required bodies to the frontend's
bounded fresh-semantic retry; it exports no effect certificate. Required bodies
invalidate partial HIR, and failed demand cannot populate the reusable instance
cache. A failed batch with no retry roots retains its actual errors. Recursive
same-key staging may supply facts while its open outer analysis owns assertion
diagnostics; the final outer provider still checks retained failures after that
key leaves the open chain.

Persistent-storage loan checks reuse that exact effect graph and the ordinary
structured loan endpoint scheduler. A request-local full-expression frame is
selected by the existing `SemanticFullExpression` roots, including a shared
frame for a constructor initializer's arguments. Typed fresh-value producers and
selected input/destination transfers determine which temporaries remain for
cleanup; the analysis does not execute an alternate cleanup interpreter or
derive object lifetime from generated C++. Builtin replacement checks its old
object's cleanup immediately, while the common root endpoint checks remaining
temporaries and protects a published reference or borrowed result. Body cleanup
summaries retain conservative rollback effects until the closed execution/failure
proof can establish a narrower path.

Macro-local returns select the exact active result region's destination type,
matched by lexical function and lambda depth, rather than the enclosing
function's return type. Transferring an owning result therefore consumes its
temporary at that boundary; actually discarding the result still records its
cleanup effects. Nested lambdas retain ordinary function-return handling.
Unevaluated expression-text and skipped-argument probes fork effect journals
and cannot publish speculative storage writes or cleanup into caller flow.

The closed source effect graph also computes a monotone may-propagate-failure
bit from typed local defined-failure outcomes, unknown GTI boundaries and exact
selected callees. It executes no GTI and adds no alternate failure semantics.
Deferred lifecycle edges remain conservative for process-initializer ordering,
alongside the unconditional cleanup effects recorded at actual
scope/full-expression and replacement endpoints. Concrete effect import
preserves deferred versus executed paths rather than flattening a conditional
destructor into an unconditional ambient write. A live borrow of persistent
storage across a call, cleanup or ordered input whose effects reach that
storage is MIR's check
([MIR](mir.md#borrow-audits-hosted-on-mir)), over MIR's own executable
effect closure.

Full-expression root indices and typed expression/failure slices are owned by
the semantic-model snapshot. Concrete-instance delta brackets reset those caches
and restore the caller's exact cache and active temporary frames on exit; an
instance cannot reuse another specialization's expression count or selected
`if constexpr` roots. Ordinary late body demand keeps the same growing model
cache but saves and restores the caller's active full-expression frames, so
analyzing a callee cannot consume or clean up a caller's temporary inventory.

Value-generic arithmetic needed before complete program HIR/MIR is retained as
an immutable declaration-ID-bound expression tree, never a borrowed AST pointer.
Substitution reuses the checked constant-operation kernel and exact-specialization
selection. Complete MIR cannot yet own this early type-formation query because
array/value arguments and class field layout shape the semantic instance itself;
the remaining L-CONST-01 staged/query-driven MIR evaluator remains the migration
goal, not a separate permanent runtime interpreter.

Missing nominal-field defaults use semantic-owned empty construction anchors,
retained across snapshots and deltas. Ordinary contextual construction analysis
publishes the exact selected operation and effects; HIR lowers that typed field
initializer, and MIR owns final-address construction, stage activation, ordering,
and rollback. Other omitted field categories do not gain an implicit initializer.
An open nominal field defers construction until concrete analysis; recursively
unresolved type arguments, value expressions, and extents are not an invitation
to check a constructor requirement outside its selected constructor's context.
Concrete selection still enforces every zero-argument operation and requirement.
Default-availability queries apply those requirements under the exact owner
substitution; a constrained-out zero-argument constructor is not queried as an
omitted default when a different constructor explicitly initializes the field.
Abstract owners remain constructible only in base-subobject position, never as
implicitly defaulted value fields.
Ordinary classes and structs require a declared zero-argument construction
operation. Field initializers and an empty field list do not synthesize one.
`classCanGenerateDefaultConstructor` retains only union zero-storage construction and stateless interface-base
initialization;
explicit structural defaults use the declared constructor's identity and access
with `classCanUseStructuralDefaultConstruction`. Default-availability queries,
factory calls, and omitted subobjects consume the same selection facts. An
otherwise eligible struct can retain designated construction alongside a
structural default declaration. Copy, move, and destruction inference is unchanged.
This revises the earlier implicit-default policy: source must opt in even when
all fields have declaration initializers. Existing generated HIR/MIR schedules
execute the explicit default, with no additional runtime operation. Constant
constructor roots match the generated HIR schedule by its generated-default
identity and exact owner, rather than the explicit source declaration ID; this
preserves compile-time construction when replacing an implicit default.

For a struct with public direct reference fields and no declared constructor,
stored-reference validation and generated constructor registration use the
same eligibility check. A generated reference initializer names its exact
reference parameter directly. Only value parameters use a generated move.
Designated lists for these structs go through ordinary constructor argument
selection, including place exclusivity, lifetime requirements and the checked
field-to-parameter mapping. Semantic borrow and effect queries project written
expressions and declaration defaults onto the same parameter order that HIR
lowers. Ordinary MIR constructor and stored-loan verification own execution.
No reverse-order reflection constructor is generated for a reference-bearing
struct, and declaration attributes still require value fields.

`SemanticAnalysisSeal` binds the stable `Program` snapshot, full `TargetInfo`,
active-statement preorder, and exact ordered source-graph/prelude provenance.
HIR copies that seal and must match the same program and target before
lowering. Admitted executable families now use their ordered MIR stages and
frontend-selected loan endpoints; M-EXEC-01 is not a pending whole-program
cutover. A new composition must extend the applicable schedule and verifier
before acceptance. Existing conservative restrictions identify unsupported
semantic/representation profiles, not permission to fall back to an earlier
executable authority.

Ordinary call/construction exclusivity follows the implemented ordered-input
schedule: a completed mutation in an earlier operand does not conflict with a
borrow first produced by a later operand. The opposite order still conflicts,
including nested helper-produced and stored-carrier loans. Simultaneous
mutable parameter accesses and pre-existing lexical loans remain independently
checked. The primary diagnostic identifies the later invalidating operand and
relates the earlier borrow; there is no automatic operand-reordering fix.

## SemanticModel

The optional `LexicalV1` source-debug profile records
accepted source scopes and bindings independently of semantic identities.
Program storage, thread-local storage and field initializers enter descriptive
initializer regions at the existing declaration-analysis decision. Their guard
saves and restores only source context, including early returns; it creates no
lookup scope and changes no ownership or constant-evaluation rule. Ordinary
locals remain in their function or lambda region. Each initializer region must
resolve to the accepted declaration binding in its exact analysis snapshot.


`SemanticModel` is a set of snapshot-owned side tables keyed by AST identity or
compiler IDs. Important facts include:

- expression type, value category, access, traits, and constants;
- binding types, mutability, ownership/drop/copy/move and transfer/share
  traits, and source symbol;
- functions, classes, enums, aliases, concepts, constructors, and lifecycle;
- each exact class specialization's distinct class ID, primary class ID, and
  canonical type/value key, plus primary-application lookup by that key;
- exact selected calls, operators, conversions, constructors, contextual
  integer operands, intrinsic identity, dispatch mode, borrow origin, and any
  exact global/static borrow place;
- exact local defined-failure origins and call-like propagation channels,
  keyed by source expression and anchored by snapshot-local source-unit
  identity plus line/offsets;
- AST-selected full-expression roots for statements and constructor
  initializers;
- class bases, override roots, abstract/polymorphic state, and destruction;
- type-owned static function identity, separate from interface instance
  contracts: static methods have no receiver or virtual roots, and use ordinary
  access, default, generic, constraint and definition-closure rules. Interfaces
  remain abstract with polymorphic destruction even without instance signatures;
- array extents, switch constants, lambdas, target selections, moves, loans,
  unsafe operations, selected execution profile, and completion context;
- concrete implicit-return movement for an exact whole move-only local or
  by-value parameter, including its borrow transport access; the fact is
  instance-local because copyability may change after generic substitution;
- static-assertion pass/fail/deferred state and concrete generic evaluation;
- the semantic analysis seal, exact program-initialization plan, exact
  program-constant substitutions, and the selected hosted-entry plan.

`FunctionInfo` and `ConstructorInfo` retain the required parameter count and a
separate program-effect owner for each declared default expression. Selected
`ResolvedCallInfo`, `ResolvedConstructionInfo`, and constructor-initializer
records carry the exact omitted default-expression suffix. The analyzer checks
that suffix in declaration scope, validates its type and supported ownership
shape, rejects recursive expansion, and closes each used default's effects into
the caller. Consumers do not recover defaults by recounting AST arguments.

The `TargetInfo` supplied before analysis also carries the one GTI-owned scalar
`TargetDataLayout`. `Frontend` rejects an unsupported value before constructing
`SemanticVisitor`, so compile-time branch selection, HIR lowering, optimization,
and backend generation all observe the same normalized facts. The semantic
model does not query native C++ or LLVM for the source `sizeof`/`alignof`
contract. Those constant queries admit target scalars, integral enums, passive
unions, valid `[[c_abi]]` records and supported fixed arrays, not ordinary
class representation layout. Native record source-order offsets/size/alignment
and passive-union size/alignment are retained in `ClassTypeInfo`.
Separately, `runtimeObjectLayoutType` validates complete concrete object types
for the declaration-bound object-size/alignment operations behind
`std::layout_of<T>()`. That representation query admits ordinary classes and
other supported carriers. It is a `constexpr` library function: constant
evaluation answers it from the same frontend layout facts as `sizeof` and
`alignof`, so a constant query agrees with them. It is not a stable
foreign-layout promise. A `[[c_opaque]] struct Name;` instead records one
incomplete nominal `ClassId` with no layout or lifecycle. Semantic type
validation confines that identity behind raw-pointer indirection at any
supported recursive pointer depth. Extern-C and native-record validation admit
those pointers while continuing to reject the handle by value or an operation
requiring its hidden representation.

Floating expression facts distinguish `SemanticType::Float` (binary32) from
`SemanticType::Double` (binary64). Semantics owns literal width, common numeric
promotion, implicit `float`-to-`double` widening, explicit-only narrowing, and
the selected width passed to constant evaluation. LLVM floating types never
enter `SemanticModel`.

Built-in numeric place updates additionally retain their selected arithmetic
domain as `ExpressionInfo::updateArithmeticType`. The destination and expression
result keep their own type. Semantics authors independent arithmetic and
checked-back-conversion failure origins at the written operator; HIR preserves
them and MIR emits separate primitive stages. Native C++ promotions are not an
authority for narrow increment/decrement or compound assignment.

For a binary operator's bounded integer-literal context, semantics recognizes
the complete literal expression, including one unary sign, checks its
mathematical value against the selected concrete operand type, and records a
signed operand fact when the sign expression itself adopts that type. HIR,
MIR lowering, and target representation consume the recorded expression
type/fact; they do not re-decide literal eligibility from native promotions.
Symbolic operands constrained by `std::numeric` (including composed concepts)
also supply that context, so equality does not reject literals that arithmetic
already accepts. Concrete integer instances range-check and retype the literal;
floating instances retain the ordinary integer literal and existing floating
operand conversion. No new MIR operation, implicit narrowing, or call-ranking
rule is introduced.

`SemanticVisitor::visitLayoutQueryExpr` is the sole authority for source
`sizeof(type)` and `alignof(type)`. It resolves aliases, recursively derives
positive concrete fixed-array size/alignment from `TargetDataLayout`, and
records an exact unsigned-64 constant on the source expression. It reports
`GTI-S2063` for unsupported representation categories, symbolic or zero
extents, and checked size overflow. Unknown types keep the ordinary
type-resolution diagnostic without a second layout error. No host or LLVM
layout query participates.

Native-record validation accepts only non-generic passive structs or unions with public
instance fields drawn from fixed-width and target-C scalars, `bool`, nested
valid native records, named native callbacks, recursive admitted raw pointers,
and positive concrete fixed arrays of admitted field elements. It rejects
methods, lifecycle declarations, bases, access sections, statics, empty and
recursive-by-value records, and
cleanup-owning or symbolic fields with `GTI-S2064`. The resulting immutable
layout is also the authority used by `extern "C"` signature validation and by
recursive unsafe-call classification when a record contains a raw pointer.

An `extern "C"` function retains two identities when it uses
`[[link_name("symbol")]]`: namespace lookup and tooling use the declared GTI
name, while `CallableDeclaration::externalSymbol` stores the validated portable
C identifier. Program-global native-symbol compatibility, reserved-`main`, generated
header, and root-storage collision checks use the external symbol. Repeated C
function bindings compare resolved signatures and safety contracts in semantics,
including pointer access, target scalar/nominal identity, unsafe/noreturn,
return-borrow facts and the resolved counted-array parameter index. Compatible
bindings preserve separate declaration/tooling identities; same-scope repeats
retain one lookup candidate. LLVM reuses the exact native function declaration,
without reconstructing compatibility from lowered machine types. HIR and MIR
copy that resolved fact; they do not reparse the attribute or derive the symbol
from the source name.

Native-union validation is a separate semantic family. It accepts a nonempty,
nongeneric, baseless public field-only declaration and computes maximum-field
size/alignment from target facts, nested valid unions, and admitted passive
records. `GTI-S2066` rejects behavior, hidden lifecycle, initializers,
references, ownership-bearing fields, and recursive by-value edges. Every
resolved member read/write is independently classified as an unsafe union
operation; emitted C++ layout is not semantic authority.

Payload-enum resolution assigns stable declaration-order variant identities,
resolves exact field types, folds copy/move/ownership/drop traits across every
alternative, and records construction and switch-pattern selections. A
concrete class field may own active cleanup, while stored borrowed state and
active recursive/non-class carriers remain rejected. Pattern bindings are
fresh immutable arm-local values. A switch over a named place observes it, so
a by-value binding is a copy and requires a copyable field; tag-only
alternatives admit move-only payloads without extraction. A switch whose
subject has `ValueCategory::Value` (a prvalue or an explicit `std::move`)
consumes it: semantics records the switch's hidden subject owner as a
`BindingInfo` (`findConsumedSwitchSubject`), marks its patterns `consuming`,
and requires each by-value field to be movable or copyable rather than
copyable. `auto&` and `mut auto&` patterns on a consumed subject are rejected
with `GTI-S2067`. The explicit move already recorded the moved place in the
ordinary flow state before any arm is analyzed. Semantics
records a switch as exhaustive only when it has `default` or every variant is
covered once with valid patterns. `GTI-S2067` owns payload shape, exact
construction, unsupported cleanup carriers, copied-pattern capability,
duplicate, and missing-variant failures. The bounded owning callable family
admits a direct enum type at ordinary source-defined free-function,
non-polymorphic method and ordinary-constructor boundaries and at exact typed
lambdas. Ordinary call analysis selects copy/move from the enum's folded
traits, so unavailable copies retain the normal ownership diagnostic before
HIR.

The same declaration-time analysis admits a direct owning-enum field in an
ordinary concrete class or struct, including a concrete generic owner, with no
polymorphism, native layout, stored-reference policy, or compiler-private
capability. Its
structurally folded class lifecycle then owns containment transport rather than
a payload-enum-specific call exception. Ordinary generic functions, methods and
constructors use that same direct transport contract. The shared check retains
the excluded polymorphic, native/runtime and operator boundaries, direct
captures, fixed arrays and direct result-carrier alternatives. A nominal type
argument alone is not a contained-ownership edge; its actual fields and
lifecycle decide containment, while recursively unsupported shapes remain
rejected. A top-level
checked-reference parameter does not contain or transfer the referent and
remains valid for exhaustive tag inspection.

AST pointers in these records remain valid only while the owning
`FrontendResult::program` lives.

## SemanticDatabase And Tooling

The embedded `SemanticDatabase` exposes snapshot-scoped `SymbolId`,
`SymbolRecord`, and `SemanticOccurrence`. Symbol records currently retain kind,
qualified name, source unit, exact name/declaration/definition spans, type,
traits, access, mutability, static/internal/default-library flags, and generated
state. Occurrences link a source span and role to the resolved symbol and may
retain selected call/construction facts. Declaration documentation comments are
normalized by the parser and retained on the corresponding `SymbolRecord`.

Occurrence recording is editor-tooling work and is gated by
`FrontendOptions::toolingOccurrences` (default enabled). The driver's
compilation and `check` paths disable it: only position queries read the
occurrence table, and not building it removes about a third of the
compiler's peak memory on large inputs. Symbol records are always produced,
because HIR and the C++ emitter resolve member identity through them.

`include/gti/language_queries.h` builds compiler-owned hover, completion,
definition, reference, rename, outline, and signature-help results over the
immutable frontend snapshot. Hover consumes the retained declaration
documentation.

`include/gti/documentation.h` owns a separate batch projection for reference
generation. `DocumentationQueries::standardLibraryIndex` accepts only a
source-, syntax-, and semantics-valid snapshot with tooling occurrences,
filters to public non-compiler-private standard-library symbols, reuses
`SignaturePrinter`, and returns presentation records made only of strings,
booleans, traits, and stable standard-library unit/offset data. The
deterministic JSON serializer omits physical checkout paths, AST addresses,
timestamps, and `SymbolId`. `SymbolId` remains snapshot-scoped and must not
be placed directly in a durable index or URL.

## Concrete Generic Reanalysis

Generic bodies are checked symbolically, then HIR requests concrete semantic
analysis for discovered function, constructor, destructor, and class-field
instances. Concrete substitutions revalidate ownership, value parameters,
packs, selected construction, capabilities, callables, and borrowed-return
origins. HIR is not a second type checker; it asks semantics for the concrete
facts it needs.

`HirLowerer` receives the immutable base `SemanticModel` and a narrow
`SemanticInstanceProvider`; it cannot start a fresh semantic request or mutate
the visitor facade. The provider adapts the existing request-local
delta/rebase bracket and reads the sealed catalog while producing an instance
model and diagnostics.

A staged constexpr worker can reuse a clean concrete instance across
different constant closures. Its bounded table lives with the worker and
expires when the declaration order, visible definitions, body revision or
reanalysis context changes. The key includes the declaration and exact
owner and function type and value arguments. Reuse checks the recorded
base reads and symbol range before rebasing a private copy for HIR. A
diagnostic, a missing body, nested evaluation or a changed work budget
prevents publication. Each closure still verifies and executes with its
own arguments. Disabling constant reuse forces fresh analysis.

The complete-return query journal retains up to 512 completed borrow
summaries in completion order. Eviction only drops the answer. The set of
distinct instances charged to the compilation and active recursive
queries are independent of retention.

Default expressions do not supply missing generic inference evidence. Once
written arguments select a concrete instance, instance analysis rechecks the
selected declaration's defaults under that exact substitution. HIR keeps the
resulting instance model alive while lowering caller-side default values; it
does not type-check a symbolic expression itself.

For an ordinary named call or construction, semantic analysis may defer a
brace argument and every following argument until candidate parameter shapes
are known. It infers an eligible `uint64_t` value parameter from the exact
array extent or brace count, selects one exact candidate without list-overload
preference, then analyzes the deferred arguments once in source order under
the selected parameter types. `ResolvedCallInfo` and
`ResolvedConstructionInfo` retain the separated type and value arguments plus
the concrete fixed-array parameter types. Braces never acquire an independent
semantic type.

For designated arguments a known, common struct target permits immediate
analysis. Otherwise the argument and its effectful suffix wait for selection
of a concrete by-value destination. Selection never probes field expressions
to distinguish struct overloads. Value fields use the ordinary implicit
argument conversion check. Reference fields bind places directly. The model
maps each input back to its field by identity for ownership and provenance.
The evaluation permutation fills explicit slots in written order and leaves
omitted default slots fixed.

A written integer literal argument is analyzed at its default type and may
match a candidate's integer parameter of another type as a
`CallArgumentMatchKind::ContextualIntegerLiteral` when its mathematical value
fits. Function, constructor, base-initializer and operator selection keep such
candidates in the same fallback tier as call-only temporary borrows: any
exact candidate discards them, and the tier still requires one unique
candidate. After selection, `adoptContextualIntegerLiteralArgument` re-runs
the operand retyping that `value == 0` uses, so the recorded expression type
and HIR literal carry the selected parameter type; MIR and the backends see an
exactly typed literal and add no conversion. Single-signature callees
(lambdas, function items, native function pointers) adopt every fitting
literal directly. Ambiguity reports append a hint naming the literal
positions; a literal outside the parameter range keeps the exact-type
diagnostic with a value-specific hint. The later bounded raw-pointer/text
compatibility ranking ignores argument positions admitted only by literal or
temporary-borrow fallback. It cannot prefer a candidate merely because fewer
literal positions require adaptation; this also holds for constructors and
base initializers.

An explicit ordinary function or method generic suffix is classified before
candidate selection using its syntax, the target parameter kinds, and the
lexical constant catalog. Closed `uint64_t` expression trees contain literals,
in-scope `constexpr uint64_t` bindings, enclosing value parameters,
parentheses, and checked arithmetic; other written arguments occupy type
slots. Type slots precede value slots. Exact overload viability consumes those
ordered vectors, performs structural inference from written call arguments,
then applies declaration-owned defaults to unresolved trailing positions in
order. An ordered registration-side constant catalog folds earlier visible
namespace `constexpr uint64_t` bindings whose initializers are themselves
closed arithmetic before generic declarations, without making later or
invisible storage available. Default type records retain
resolved symbolic `SemanticType`s, and default value records retain normalized
parameter-identity expression trees; neither is source text. Concrete instance
reanalysis substitutes the complete result just like inferred fixed-array
extents. This is frontend authority:
native template deduction/defaults are not consulted and failed candidates
cannot leave partial substitutions in shared semantic state.

An ordinary constructor can add inference-only local type parameters inside
its owning class's generic scope. Candidate analysis infers them solely from
written arguments, checks inline and trailing constraints after substitution,
then records the declaration, concrete owner, ordered local type/value
arguments, concrete parameters, requirements, and instantiation site in
`ResolvedConstructionInfo`. Concrete constructor analysis revalidates those
requirements before HIR. The instance key includes all local generic
arguments, so equal native layouts do not merge semantic instances.

Each reanalysis runs on the one shared analyzer inside a detach/restore
bracket (`InstanceAnalysisScope`): the accumulated model is detached, the
instance is analyzed into an empty delta `SemanticModel` whose lookups fall
back to the detached base, and the bracket then restores the base model,
diagnostics, and identity counters. Instance analyses are strictly
sequential. The delta records only what the instance produces — reads reach
base facts through the fallback, loan tables deliberately restart rather
than fall back, and record mutators copy a base record into the delta before
updating it. This keeps per-instance cost proportional to the instance body
instead of the whole program, with observable identities and emitted output
unchanged for inherited declarations. New declarations found only in a selected
dependent branch receive IDs above a request-wide symbol identity ceiling. The
ceiling advances in sequential analysis order and resets with the request; it
is not restored with body-local counters. Thus distinct concrete-only locals
cannot collide even when instances have identical source names or different
types. These delta symbol records remain concrete and are handed to HIR without
mutating the immutable primary snapshot. Discarded arms are still unanalyzed.

### Trusted Prefix Preamble

Most of an editor snapshot's semantic work is the standard library:
registration of every loaded unit and, under `Reachable` analysis, the
library bodies the open file reaches. Neither depends on the open file, only
on which trusted units precede it. A frontend caller may pass a
`SemanticPreambleCache` (`include/gti/semantic_preamble.h`) through
`FrontendOptions::preambleCache`; the frontend then analyses a program's
*trusted prefix* once and resumes every later analysis of a program with the
same prefix from a copy of that state. `gti check` and builds do not set it,
and an analysis with the raw-pointer audit enabled never uses it. The
`gti-test` runner sets it, with a shared `FrontendCache`, for complete checks
and executable builds through `driver::FrontendReuse`: a resumed analysis
reports the diagnostics a fresh one does, and MIR that differs only by a
consistent renaming of the identities registered above the prefix.
`gti-test --isolate` compares the runner's verdicts with fresh `gti`
processes. `--preamble never` and `--preamble always` run every in-process
test without and with an adopted preamble, and both have to agree.
Include-fix trials of such a compilation run without the cache.

An inferred local whose initializer failed in a deferred body retains its
symbol and the identity of its declaring function for editor queries. While
that body is unreached, executable lowering omits the unresolved recovery
symbol. Reaching the function replays its original diagnostic before lowering.

- **Prefix.** The leading units of the compilation order that are
  compiler-trusted and not the entry unit; their declarations are a prefix of
  the program's declaration list. For bounded editor analysis the prefix can
  include imported module interfaces when the entry comes last, source
  ownership is known, and every untrusted import belongs to a named
  module without visibility of the entry. An interface and its separate
  implementations can be checked together inside the prefix. The key
  records these pairs. If the entry is either half, the frontend checks
  the module with the entry instead.
  These modules retain ordinary body checking and can demand trusted bodies.
  If checking this prefix fails, construction retries the leading trusted
  declarations and adoption checks the remaining declarations normally.
  A `SemanticPreambleKey` names the analysis
  configuration, every prefix unit by identity, path, digests and exact
  parsed declarations, and the whole source graph by unit identity and
  import/re-export edges (registration publishes each declaration's visibility per
  consuming unit, so a program with other units cannot share the tables), so
  a changed or re-parsed library unit, or another import graph, selects
  another preamble (the cache keeps a few, least recently used first).
- **Building.** `SemanticVisitor::buildPreamble` analyses the prefix
  declarations as a program of their own with complete trusted bodies, then
  freezes the analyzer: its session state (catalog, model, flow state,
  analysed-body sets, identity counters) becomes the preamble, which also owns
  the prefix program so the syntax that state refers to stays alive. Program
  initialization and the hosted entry are not planned for a prefix. While a
  preamble is built, every body that bounded analysis would have deferred is
  analysed in place but *held back*: its body diagnostics and the function
  records it consulted are kept beside the body instead of being reported.
  With `FrontendOptions::deferPreambleBuild`, an analysis that finds no
  cached preamble does not build one: it runs as bounded analysis without a
  preamble (which reports the same diagnostics) and returns a
  `SemanticPreambleBuild` in `FrontendResult::deferredPreambleBuild`. The
  build owns copies of the source graph and sources and shares the prefix
  declarations, so a caller can run it on another thread after the analysis
  has finished; it stores its result in the same cache, and reuses an entry
  another build stored meanwhile. A complete prefix costs several times a
  bounded analysis of one file. The editor normally builds it in the
  background, with an exception for large module graphs on open
  (see [Reusable frontend work](lsp.md#reusable-frontend-work)).
  Prefix construction receives the caller's cancellation token and uses the
  same cancellation checkpoints and catching boundary as ordinary `check`.
  An invalid or interrupted prefix returns no preamble. Interrupted state is
  never frozen or cached, and the frontend reports cancellation. A completed
  preamble detaches caller-owned source, metrics and cancellation pointers
  before caching. Cancelling a later resumed analysis preserves that complete
  cached prefix. Frozen expression types, places, ownership events and
  constants use immutable tables shared by resumed models. A local record
  takes precedence over the prefix for the same syntax node. Expression
  counts include each such node once. The model still applies instance
  inheritance separately. Request-only staging and query caches are released
  on detachment because adoption and editor queries start with fresh caches.
- **Resuming.** `SemanticVisitor::adoptPreamble` makes the next `check` copy
  the preamble's session state (the compiler-generated copy of
  `RequestSessionState`, with the catalog deep-copied and request-local
  budgets replaced), reopen the catalog, and run the registration passes over
  the declarations after the prefix only: the whole-catalog passes start at
  the adopted class, enum, alias, concept and function floors, and native
  record and union shape states persist in the session so later records can
  refer to earlier ones. The body phase then analyses only the remaining
  declarations, with a call journal, and finalization runs under the same
  `LateFinalizationScope` late demand uses, with the forwarding, call-use,
  candidate and occurrence counts recorded when the preamble was frozen, so
  every whole-program pass confines itself to what this analysis added;
  program initialization is planned for the whole program.
- **Reaching held-back bodies.** A held-back body is complete in the adopted
  model, but it is reported, and shown to HIR as analysed, only once this
  analysis reaches it: the functions the entry bodies demanded, the bodies a
  required-body request names, every body under complete analysis, and
  transitively the bodies those consulted. HIR's primary-body requests and
  the functions a concrete instance analysis consulted reach bodies the same
  way; an error among a reached body's diagnostics fails that request exactly
  as a fresh late analysis would have, so the repeated analysis reports it in
  the pass. Diagnostics for the open file are therefore those of bounded
  analysis, and a library body nothing reaches stays the library's own
  `gti check` concern.
- **Shared concept proofs.** A preamble also owns the requirements proved of
  argument types built only from its own classes and enums
  (`SemanticPreamble::ConceptProofKey`), shared by every analysis that adopts
  it. Eligible are a named preamble concept, or a requirement written in a
  prefix declaration and queried with that declaration's lookup scope; both
  are evaluated in their declaring unit, which sees only its own declarations, visible import exports and prelude,
  so no later unit can change them. Only satisfied requirements are recorded,
  and only from an evaluation without assumptions over closed arguments: when
  a substituted instance's constraint is active, the query is evaluated once
  without the active requirement scopes, and a failure falls back to the
  ordinary assumption-aware query. Reuses and records are reported as
  `semanticConceptProofReuses` and `semanticConceptProofRecords`.
- **Shared initializer-effect results.** Program finalization closes
  initializer and storage-borrow effects over every concrete instance the
  program's bodies reach (`closeConcreteProgramEffects`), each analysed by a
  worker. A query whose target and type arguments are all the preamble's own
  declarations reads only the preamble, so its exported effect graph is the
  same in every adopting program; the preamble records it
  (`SemanticPreamble::EffectQueryResult`) in symbolic form: nodes in order,
  edges to other queries by identity, and only stable preamble owners
  otherwise. A later snapshot replays it with fresh local identities and
  registers and schedules the referenced queries exactly as the analysis
  did. Only clean, valid analyses are recorded, and a result with
  storage-use syntax, storage-borrow checks or non-preamble owners is not
  shared. The worker's own reaching of held-back preamble bodies affects only
  its private copy, so it is not counted in `semanticPreambleReachedBodies`.
  Replays and records are reported as `semanticEffectQueryReuses` and
  `semanticEffectQueryRecords`.
- **Identity.** Registration of the prefix is literally the preamble's, so
  trusted declaration identities, the instance-reuse registration fingerprint
  and symbol identities below the prefix ceiling are the same in every
  resumed analysis; the rest of the program registers above them. The syntax
  the preamble synthesized (generated constructors, `constexpr for`
  expansions, expression aliases, implicit field-initializer anchors) is the
  same object in every resumed analysis, so the instance-reuse journal treats
  it as stable rather than snapshot-owned; the instance cache's generation
  context names the preamble's process-unique identity, so such entries are
  never served under another preamble of the same units.

`FrontendWorkMetrics` reports preamble builds and adoptions with their time,
the held-back bodies and how many were reached. The `trusted` invariant
of `gti-corpus` analyses every example and standard-library test fresh, resumed
from a preamble twice (built, then adopted) and completely over a preamble,
and requires the application-located diagnostics of the complete check, a
subset of its library diagnostics under bounded analysis and exactly its
diagnostics under complete analysis.

### Application return reuse

The [application return cache](https://github.com/lang-gti-official/rfcs/pull/18)
replays specific checked expressions. The shared
`analyzeFunctionBody` path asks `analyzeApplicationReturn` after registration,
signature checks and parameter binding. A hit replaces statement checking
for a single return. Enclosing flow checks, function contracts, HIR, MIR
and verification still run. This also covers a concrete function whose
sole generic type parameter is bound to `int` throughout the signature.
The general generic declaration is still checked.

| Read | Admission and replay |
| --- | --- |
| Request | The semantic context includes target, flags, source owners, program policy and limits. Separate occurrence and definition policies. Completion, recovery with invalid syntax or source, raw audit and lexical debug requests take the ordinary path. |
| Local inputs | Recheck an explicit integer result and immutable integer parameters, with no packs or defaults. Match unit, function name, concrete mode, parameter names and the ordered expression tree by length-framed token spellings. Each variable must resolve to this function's current parameter. |
| External demands | Only unsuffixed integer literals, those parameter reads and built-in binary arithmetic qualify. No callee or storage summary is needed. Reject generated tokens, calls, other names and unsupported shapes. A different body with the same typed tree and shifted locations can share this answer. |
| Output | A clean return records integer constants and contextual operand flags in postorder. Rebuild full-expression membership, types, failure origins and occurrences using current nodes. Parameter reads run in the current scope to bind places and symbol IDs. A successful answer has no diagnostics to relocate. |

The cache retains at most 256 answers with up to 64 expression nodes per
answer. Larger requests fall back to normal checking. A missing result,
eviction or `FrontendOptions::reuseApplicationBodies = false` leaves all
semantic work on the ordinary path. The semantic body census counts fresh
statement checks. The two application hit counters count restored returns
separately from whole instance reuse. To judge usefulness, compare ordinary
multi-file edits with fresh checks. Include calls, generic functions and
borrowed values where relevant. Count misses and invalidations alongside
hits and measure the remaining analysis time.

### Instance Reuse Across Snapshots

An editor snapshot re-derives the same library instances on every keystroke:
`std::vector<std::string>` members or formatting internals have unchanged
inputs whenever the standard library is unchanged. A frontend caller may pass
an `InstanceAnalysisCache` (`include/gti/instance_analysis_cache.h`) through
`FrontendOptions::instanceCache`; bounded (`Reachable`) analysis then reuses
its own earlier instance deltas instead of repeating them. Complete analysis
(`gti check`) never reuses instances; artifact builds reuse them only within
one analysis (see [Instance Reuse Within One
Analysis](#instance-reuse-within-one-analysis)). The semantic analyzer gains no
second analysis path: a reused
delta is exactly what `InstanceAnalysisScope` produced in an earlier
snapshot, and every request still flows through the same provider calls.

- **Eligibility.** The declaration (function, constructor, destructor or class
  field initializers) is compiler-trusted, and every class/function type and
  value argument names only compiler-trusted classes and enums (no lambda,
  function item, open parameter or symbolic value). Designated constructors are
  ineligible because their syntax is generated per snapshot.
- **Generation.** Entries belong to a generation keyed by the frontend cache
  context and analyzer configuration, every compiler-trusted unit by identity,
  path and digests together with the exact parsed declaration trees the parse
  cache shared (the generation retains them, so an AST address can never be
  reused by another allocation while an entry lives), and a fingerprint of the
  trusted declaration identities registration assigned: symbols up to the
  registration ceiling, functions, classes and their constructors and
  destructors, enums, concepts, type aliases, generic parameters,
  default-argument effect owners, and every exact class specialization
  wherever it is declared. Registration numbers declarations in program order,
  so an application unit ordered before a library unit can renumber library
  declarations; the fingerprint then selects another generation. Within a
  generation, keys use snapshot ids directly.
- **Journal.** While a reusable candidate is analysed, its delta journals what
  it read from the base: base symbol identities (by id or by declaration
  span, from bindings, places and resolved symbols), base lambda identities,
  and any base-owned synthesized syntax. Body-local identities are assigned in
  demand order, so an edit that adds a local before a library call renumbers
  them; on reuse each journaled identity must still denote the same
  declaration, otherwise the entry is rejected and the instance analysed
  afresh. A delta that read snapshot-owned synthesized syntax (a designated
  constructor, a constexpr-for expansion or expression alias of the base) is
  never stored. Implicit field-initializer anchors of trusted fields are
  instead shared through the cache: an anchor holds only its field's name
  token, so every snapshot presenting that field receives the same anchor and
  HIR's identity check against the base anchor still holds.
- **Identities.** A delta's concrete-only symbols keep the range they were
  first allocated. Reuse requires that range to lie above the current base and
  apart from every other delta of the request, then reserves it, so later
  instance analyses and late demand continue above it exactly as
  `instanceSymbolCeiling` already guarantees. A delta that allocated lambda,
  function, constructor or generic-parameter identities is not stored.
- **Consulted facts.** The functions whose facts the analysis read (the late
  demand probe) are stored with the entry and must denote the same
  declarations. If any are pending, the compiler runs the ordinary analysis
  attempt and its late demand before retrying reuse. This preserves the order
  in which the attempt, deferred bodies and final delta allocate identities. A stored delta never consulted a non-trusted function.
- **Results.** Only diagnostic-free analyses are stored, so a reuse reports
  nothing a fresh analysis would have reported. Entries are published to the
  cache only once HIR is final; an analysis that is repeated with required
  bodies, or whose late demand failed, stores nothing. A reused delta is
  rebased onto the current base, adopting its request-wide facts (place
  snapshot, execution profile, program kind and embedding plan).

The cache is bounded by entries, estimated bytes and generations (LRU), and a
generation whose units have the same paths but other syntax supersedes the
earlier one. `FrontendWorkMetrics` reports reuse hits, misses (with rejected
entries), ineligible requests, stores and the time spent validating and
copying entries. The `reuse` invariant of `gti-corpus` analyses every example fresh and
then twice through one cache and requires identical diagnostics, HIR inventory
and MIR modulo a single program-wide alpha-renaming of body-local symbols,
keyed by exact HIR binding identity and source declaration identity/role.
A shared source declaration retains its complete sorted set of concrete HIR
bindings; distinct symbols may not claim the same binding. Concrete-only locals
still require their original one-symbol/one-binding bijection.
This includes ordinary locals and parameters in late-demanded bodies: reserving
a cached concrete range can shift their subsequent allocation too. The earlier
concrete-only comparison incorrectly treated such harmless shifts as changes.
Non-local base symbols, fields, all non-symbol
identities and every instruction/loan/cleanup fact remain exact; swapped,
aliased or cross-body references are not equivalent. Its fixtures cover edited
bodies, changed declarations, an
edited library unit and complete analysis.

### Instance Reuse Within One Analysis

The program-effect sweep (`closeConcreteProgramEffects`) follows initialization
and cleanup roots. HIR can demand an instance that the sweep already analysed.
A bounded analysis can reuse that result even with an adopted preamble.
When the editor supplies a cross-snapshot cache, trusted keys continue through
that cache. Other eligible keys can read a separate, bounded, analysis-local
cache populated by the sweep. Only the sweep supplies those entries. HIR
misses for application code are checked normally and never populate the
editor's cross-snapshot cache. The local cache uses the standard instance
limits and expires with the analysis. A new edit runs its own sweep.
Without a supplied cache the analysis uses its own cache for all eligible keys.
`FrontendOptions::reuseInstancesWithinAnalysis` turns this off; only tests do,
to obtain a baseline. The entry, journal, identity and consulted-function rules
above apply unchanged, except:

- **Every source unit.** No declaration or type changes during one analysis,
  so instances of application declarations and of application types qualify
  too (`reusableInstanceUnit`).
- **The sweep stores, HIR reuses.** The sweep's worker journals each function
  instance it analyses and stores the delta when the analysis is valid, its
  late demand is clean and it reported no error. The sweep never consumes an
  entry, since it needs the effects its own analysis records. Entries are
  published as soon as they are stored, because nothing outlives the cache.
  A worker analysis that created expanded or synthesized syntax (constexpr-for
  and reflection expansions, generated expressions) is not stored: that syntax
  lives in the worker's arenas and is freed with the worker. The worker
  allocates identities above every range handed out so far, and the analyzer's
  `instanceSymbolCeiling` follows the worker's.
- **Identity gaps.** A sweep delta's range can lie below the analyzer's current
  symbol ceiling, inside a gap reserved for instance deltas that no symbol
  record occupies (`SemanticDatabase::identityUnassigned`). Reuse accepts such
  a range only when every identity in it is unassigned and it overlaps no
  other delta's range. Each instance analysis that finishes in this mode
  reserves its own range, so a later reuse cannot overlap it.
- **Pending consulted bodies.** When bodies the entry consulted are still
  pending, the analyzer demands them first and then reuses the entry instead
  of analysing the instance again. Those bodies belong to the program either
  way.

In an earlier 7,900-body application measurement before the sweep was
restricted to plan roots, this removed about 40% of generic instance analyses and
about 9% of retired instructions. A cold build of the same application retired
about 10% fewer. The `reuse` invariant of `gti-corpus` and
`instance_reuse_fixtures` compare this mode with an analysis without reuse,
under the same comparison as above.

A complete-range requirement is checked symbolically before its concrete
iterator and sentinel types exist. The primary analysis therefore uses private
range-derived carrier types for generated `begin`/`begin_mut`/`end`,
dereference, comparison, and increment operations, and records `size()` as the
exact `std::size_t` fact supplied by `sized_range`. These carrier types never
become public associated types. Concrete instance analysis selects ordinary
source members or the fixed-array strategy, and the instance delta suppresses
any inherited symbolic operator row that the concrete body replaces with a
built-in operation. HIR accepts a generic-primary range plan only as a shape
proof; every emitted concrete plan still contains exact protocol identities,
loan shape, and checked fixed-array operations.

An inferred local in a generic function or a method of a generic class can
have an initializer that is valid under the active requirements and acquires
its concrete type at instantiation. The canonical example is `auto value = *first` under
`std::input_iterator<Iterator>` when no `std::dereferences_to` requirement
names the element type. The shared `SymbolRecord` remains `Unknown` and carries
`instanceDependentType`; each concrete HIR instance owns the exact inferred
binding type. `LoweredProgram` preserves that declaration marker while its
concrete bodies remain fully typed. Instance reanalysis never writes a
specialization's type into shared semantic state, so specialization order,
failed candidates, and the presence or absence of any instantiation cannot
change the generic declaration. Tooling presents the source declaration as
instance-dependent `auto` rather than selecting an arbitrary concrete type.

An omitted lambda parameter type creates a separate deduction position.
The signature query uses an isolated semantic model to discover argument types
from a call or a structural requirement. Only the type tuple returns to the
declaration. If replay needs a deferred body, the owning request completes
that body and retries discovery with a fresh probe before using the tuple.
The worker inherits the move state at the lambda. On its
first statement only, it reuses the checked type of a move already recorded
in that statement's ownership events. Matching uses the exact expression
node. Another move of the same place still observes its consumed state,
and the ordinary analysis checks captures, loans and subsequent uses.
When discovery revisits a procedural call whose result is being
checked, it analyzes the same sealed expression in the isolated model. The
active invocation and selected function identify that expression. This keeps
the original hygiene domains and lambda identity without expanding twice.
New calls, including generated calls, still follow normal expansion limits
and cycle detection. The ordinary lambda checker evaluates captures and
checks the first body in the declaration scope. Additional tuples use
independent syntax keys for body facts and refer to the original capture
symbols. HIR links each additional signature to its lexical environment and
verifies the capture types, modes and binding identities before propagating
construction context.

A lambda's checked-reference result records its selected argument origin and
result access in `LambdaReturnContext` and `LambdaInfo`. Parameter inference
uses the shared return-summary machinery with a checked-reference reborrow
policy: a mutable result requires mutable input, and a read-only result may
weaken mutable input authority. Every return independently proves that it
reaches the selected parameter through ordinary reference/field ancestry.
Capture origins and local storage still fail that proof. Concrete generic
reanalysis retains the selected expanded argument index and access, so HIR
and MIR consume the same contract. This extends direct and generic lambda
invocation without changing named-function inference or the existing
signature-erased invocation-pointer contract.

A dependent `if constexpr` can introduce a lambda only while checking a
concrete instance. A later instance calling that value still needs its
signature, invocation capability and result borrow facts. After late demand
and effect checks, a successful instance supplies these facts to a request-local
table keyed by the complete concrete lambda type. This includes the enclosing
type and value arguments. Lexical records retain priority. The table contains
no body, capture bindings or declaration pointers, so it cannot authorize a
new specialization or stand in for the producing instance in HIR. Speculative
workers see a copy-on-write snapshot. Failed instances publish nothing and
a fresh request starts empty.

A lambda type separates physical closure shape from concrete identity. Its
ordinary type arguments hold the result, parameters, and captures; dedicated
identity fields retain the lexical declaration plus the enclosing
class/function type arguments and class value arguments. Concrete reanalysis
reuses the lexical declaration and substitutes both parts. This distinction is
required even for captureless lambdas with identical signatures: two enclosing
generic instances may give the same source body different compile-time meaning.
Function and constructor instance identity includes bounded inferred and
explicit `uint64_t` arguments. Lambda identity retains enclosing function value
arguments as a separate identity component rather than treating them as
capture or signature types. Copies of a semantic type share immutable enclosing
arguments. Substitution builds a new context for the concrete instance. Types
with no enclosing arguments carry an empty handle.

Each lambda capture records its new binding symbol, original source symbol,
exact type and traits, initialization mode, and initializer expression. Bare
captures are immutable copy snapshots. The only owned initializer is
`[target = std::move(source)]`, where `source` resolves in the enclosing scope
to an available local or by-value parameter. Semantics invokes the ordinary
move intrinsic and place-state authority before introducing the new immutable
target binding, so later captures observe the source as moved. Explicit `&name`
and `mut &name` captures instead retain shared/exclusive checked dependencies.
The common stored-field path identity includes lambda captures as well as record
fields. Each dependency preserves its origin place, access and parent loan;
copy/move captures of borrowed carriers retain their nested dependency paths.
Multiple independent parents are represented explicitly, rather than collapsing
all captures onto one parent. Global/field capture spelling remains rejected; a
named local reference may select a field first. A capture with an initializer
(`analyzeCaptureValue`) has no source binding: its initializer is an ordinary
expression of the enclosing scope, its mode is `Copy` when that expression is a
place and `Move` otherwise, and a list that has one is checked for conflicting
accesses as the arguments of one call are.
Inside the lambda body a by-reference capture symbol is a flow place rooted at
the capture, like a reference parameter: its loan places keep their field
projections, and every access through it is checked against live overlapping
loans, so a write through the capture conflicts with a live alias of it while
disjoint fields stay independent. A capture list still resolves its
initializers in the enclosing scope, where an enclosing closure's capture is
not a place; capturing it by reference therefore remains rejected.

Explicit `&this` and `mut &this` captures borrow the instance receiver's ordinary
place. Their environment fields use the same reference types, retained
origins, access modes and loan endpoints as named reference captures. Inside
the lambda, semantics records an expression alias from `This` to the resolved
capture binding. Classification, retained-dependency analysis and HIR lowering
follow that alias, so the backend receives an ordinary checked-reference
capture rather than rediscovering receiver semantics. The existing
`lambdaDepth` guard keeps captured receiver text outside the enclosing method's
text-field relay bookkeeping. Static contexts and missing receiver captures report
`GTI-S2027`; bare `[this]` is rejected by the parser. Tooling presents the
capture's type and members but never renames the `this` keyword.

## Confined Callable Contracts

Checked reference erasure is a declaration-bound capability over the existing
borrow model. Erase/restore calls publish exact argument-origin and access facts;
restoration additionally records an unsafe exact-referent-type obligation.
Resolved restoration records the referent's exact checked field paths, types
and access modes. The checked opaque input is the conservative witness for
these nested dependencies. A body-derived `restoresReferenceResult` summary
propagates that proof through ordinary helpers only when every return restores
the same declared borrow argument, including reference-local aliases. Concrete
instances recompute their field paths. HIR preserves the summary and MIR
independently verifies the restore operation, witness and helper-return chain;
a reference-return signature alone never establishes it.
The erased referent is opaque and nonconstructible. A typed GTI invocation
pointer admits only exact safe stateless targets and records their function or
lambda identities before HIR. Its erased signature retains GTI failure and
ownership conventions but cannot encode a borrowed result origin yet. Neither
capability obtains semantics from a public `std::*` spelling.

Source-defined callable views compose these capabilities with ordinary reference
fields and captureless invocation thunks. A constructor's single-reference
helper initializer can retain the helper's checked argument-origin projection;
the actual selected helper call and result remain verified executable operations,
not a backend reinterpretation of the formal argument. An unrelated wrapper
uses the same rule. Current native reference-member preparation supports an
ordered prefix of exact no-failure reference helper initializers; extending that
preparation to arbitrary fallible helper calls is a separate lifecycle goal.

An exact checked-reference relay with no callable-use contract can forward a
borrow of callable state without acquiring ownership or invocation permission.
Other callable boundaries still require their existing confined/owned contract.
Generic local reference bindings may be invoked just like generic parameters
and fields; concrete reanalysis establishes the exact target. Captureless lambda
parameters may expand a surrounding lexical type pack, with the same concrete
binding and ownership checks as an ordinary function pack.

Deferred expression discovery preserves the lexical identity of a lambda by
source unit/path, bracket offset and originating compile-time expansion. Macro
argument copies retain that origin independently of their fresh hygiene lookup
domains; concrete enclosing generic arguments and capture types remain part of
the ordinary lambda `SemanticType`. A successful isolated macro probe publishes
only callable shape, traits and invocation identity, with speculative capture
binding identities and initializer pointers removed. These shapes have an
ID-only lookup; AST lookup requires an actually analyzed lambda body. Discovery
publishes no executable expression facts, calls,
loans, capture initialization or cleanup. Every forced occurrence reuses the
lexical type identity while ordinary lambda analysis checks its actual capture
initializers and body in caller flow. Repeated forcing therefore constructs
separate closure values of one lexical type, and repeated ownership consumption
is still rejected by the shared place/value-state rules.

An executable scoped result region contributes to lexical local-binding depth
even when its caller is a namespace, instance-field or static initializer.
Explicit and inferred declarations, checked references, structured bindings,
mutation and automatic cleanup therefore use ordinary local rules. The region
does not invent a function declaration or effect owner: initializer effects
remain attributed to the real enclosing initializer, local returns target the
region, and callable-body lexical demand advancement keeps its original
eligibility.

A direct by-value or checked-reference generic parameter may acquire a `Confined` callable
contract when its visible body invokes it or forwards it to another proven
confined parameter. Each call site records an exact parameter list, result
type, required receiver access, and selected concrete lambda or `operator()`
target. A call used as a `void` operation has a `void` result requirement. A
condition supplies exact `bool`; an explicitly typed initializer, assignment,
or enclosing return supplies an exact non-reference value type. A direct
generic-parameter or generic-field invocation used as a call argument can also
take its result requirement from the uniquely selected outer parameter. The
contextual-argument pass inspects declaration types without evaluating the
receiver, defers that argument and its suffix, then analyzes them once in
source order after selection. Named functions/methods, constructors, lexical
lambdas, function items, and concrete call operators share this rule. A
callback's eventual concrete result does not choose between outer overloads;
an ambiguous outer signature remains ambiguous. Unknown arguments do not
deduce an outer generic parameter. If the outer receiver is itself an open
generic callable, a directly nested callable argument instead retains an
explicit `inferResultFromInstantiation` requirement in the semantic contract.
Concrete reanalysis selects the inner result and checks the outer invocation;
it must resolve a non-void, non-reference, non-borrowing, non-lambda value before
HIR copies the exact signatures. This is not inference from the enclosing
return type or backend representation. Tooling labels unresolved declaration
requirements as deferred rather than presenting an unknown type as exact.
Raw pointers remain non-owning values under their ordinary language rules.
`std::string_view` may denote static literal storage or retain an owner
dependency; accepting the type does not erase an expression's tracked borrow
or permit its escape. The callable boundary does not reclassify either as
ownership. In an `auto` conditional initializer, direct callable arms may
also retain `inferResultFromInstantiation`. An unknown arm is never represented
as `void`. The symbolic binding stays instance-dependent until concrete
reanalysis validates both arm types and publishes one exact binding/result
type. Plain open-callable `auto` initializers, reference results, tracked
borrowed-state results and lambda-identity results remain rejected.

Reference callable parameters reuse ordinary reference binding and loan
analysis. The contract's symbolic callable type names the referent, while the
concrete formal in HIR/MIR retains its reference type and access mode. A
checked dereference preserves the parameter's invocation identity; field,
index and raw-pointer projections do not qualify as the whole callable.
MIR validates confinement, reference access and repeatable capability as well
as the actual receiver/argument loans. Borrowed invocation and forwarding do
not introduce a new environment, allocation, ownership transfer or drop.
The caller's object remains live across the call, including defined-failure
cleanup, and existing escape/transport checks still apply.

Confinement applies equally to lexical lambdas and nominal callable objects.
Once a generic parameter is invoked, it cannot appear within that function's
return type unless every reachable valued return is the exact final
`std::move` of that same parameter, and it cannot pass through a target
parameter without another proven `Confined` contract. The exact-return case
retains the confined invocation boundary while recording an independent owned
transport fact; it permits repeatable read or mutable invocation, but never a
once-callable requirement or forwarding edge. A callable object that is never
invoked through the generic parameter retains ordinary value-transport
semantics. Invalid escape and forwarding edges are rejected before HIR, so
later phases never receive a false confined fact.

After forwarding contracts reach their declaration-order-independent fixed
point, semantics first resolves every provisional lexical-lambda argument
boundary against the selected target parameter. If the target did not acquire
a `Confined` contract, the call is rejected before HIR rather than retaining a
false boundary fact. A forwarding edge whose target directly or transitively
requires `Once` must pass the source parameter as `std::move(source)`. The
ordinary path-sensitive value-state analysis then owns cardinality: sequential
or possibly repeated forwarding is rejected, while mutually exclusive
returning branches may each contain one explicit move. Semantics then audits
every resolved use of an invoked
parameter by parameter symbol identity. The callable expression of each
recorded direct invocation and the exact argument of each proven confined
forwarding edge are permitted; assignment, local copying, field storage,
capture, and any other ordinary value transport are rejected. Expression uses
carry their resolved symbol, while a lambda capture retains the canonical
declaration symbol it captured. Pending unproven forwarding and callable return
shapes keep their dedicated diagnostics, so this audit does not produce a
second error for the same invalid edge. Same-spelling shadowed locals have
distinct symbols and are not part of the callable contract.

`CallableBoundary` and per-argument boundary records replace the former
non-escaping booleans in semantics. Concrete generic reanalysis substitutes
symbolic result and parameter types before validating the selected target, so
a symbolic `T` requirement cannot leak into a concrete `int32_t` instance.
The earlier exact-return/one-field construction transport shapes remain
ordinary clients of the general owned entry rule below, not its exclusive
body syntax. An exact same-type return may coexist with a
`Confined` contract when that parameter has repeatable signatures, no
forwarding edges, and mutable access only when declared `mut`. A callable
argument at either transporting boundary must use explicit `std::move`, remain
exactly typed and movable. Checked borrowed state retains its ordinary
origin/escape/drop obligations through the transfer; unreviewed raw-pointer
capture state is not upgraded. Local closure environment movement and cleanup remain
represented independently and supply its concrete lifecycle evidence.

After confined forwarding reaches its fixed point, a source-defined function's
otherwise ordinary direct by-value type parameter, or nominal generic carrier
such as `Owner<T>`, receives an `Owned` value entry contract. This contract
describes the concrete parameter type, not a
prescribed return/constructor expression. Branches, local owners, normal
transfers, and cleanup therefore use ordinary concrete semantic analysis and
MIR lifecycle verification. It neither upgrades an existing confined contract
nor permits an implicit caller move or unchecked raw capture state. MIR requires
the exact initially available parameter place and, for lexical values, its
initially active cleanup obligation; calls retain their exact consuming input.
An ordinary `CallInput` may stage a nominal carrier after its explicit move.
Verification follows the exact single-use stage back to the ownership event;
the prepared lifetime and its handoff remain independently checked. This does
not admit a reference parameter, bodyless transport, implicit closure copy, or
unchecked raw stored state. A checked borrowed carrier transfers its precise
stored dependencies to the new field paths, not a reused source carrier identity.
Final by-value generic packs receive the same contract per concrete closure
element. Declaration contracts retain the source formal index; instantiated
contracts and call boundaries use flattened argument indices, so fixed prefixes
and non-callable elements cannot shift ownership onto a different argument.
Explicit whole-pack expansion preserves the existing copyable-element copy /
move-only-element move rule. Each copied element gets a fresh prepared lifetime;
moving any move-only element consumes the source pack. Ordinary call arguments
still require explicit closure transfer and preserve checked capture loans.
General native template shape composition and
additional erased allocation/failure profiles remain separate extensions.
The supported public `function`/`move_only_function` wrappers are implemented
in ordinary `<std/functional>` source with their exact signature families,
ownership, dispatch and cleanup evidence; this boundary is not a claim that
those clients are still missing.

Contextual namespace-function selection deduces ordinary fixed arguments and
the final value pack before comparing a confined invocation signature.
Substitution precedes `concreteCallArguments` expansion; forwarded elements
use the same value/read-only/mutable-reference matching as ordinary pack
invocation.
An effect-free function name may defer its own selection without postponing
later typed arguments. Effectful contextual producers still defer their suffix,
and concrete HIR/MIR retain source-order call-input stages. An open forwarding
pack cannot distinguish overload arities; a unique eligible item can remain
symbolic until the ordinary concrete invocation check. Failed contextual
selection owns its diagnostic instead of suggesting an unspellable explicit
function-item type.

Each exact callable signature also retains a `Read`, `Mutable`, or `Once`
invocation capability. An immutable by-value generic callable parameter
requires read-callable invocation. A `mut` by-value parameter permits mutable
invocation and accepts either a read-callable or mut-callable target; concrete
reanalysis records which one was selected. A lambda with an exclusive borrowed
capture is mut-callable and noncopyable; other lambdas are read-callable. Value
capture fields remain immutable whether initialized by copy or owned move.
A class `operator() ... mut`
is mut-callable. A direct `std::move(operation)()` on a by-value generic
parameter requires `Once`, consumes that parameter place, and may select an
exact read-callable, mut-callable, or trailing-`&&` once-callable target.
Ordinary move-state analysis proves at-most-once use across branches and loops;
confined forwarding into a once-callable parameter must likewise move the
source. A consuming-only target cannot satisfy a reusable read or mutable
client. `GTI-S2046` reports capability and confined-forwarding mismatches
before HIR lowering, while ordinary move diagnostics own repeated use.

Explicit consuming invocation retains a full-expression owner even when the
receiver requires active cleanup. An immediate nominal or stored-lambda field
invocation in a consuming method additionally records `retainedReceiverProjection` on the exact
resolved Move and a `ConsumeReceiver` ownership event. It requires a writable
owned field-only path rooted in `this`, consumes availability, and leaves
cleanup ownership with that receiver. Only transparent callee grouping is
ignored: a Move used as an argument, returned value, or member-access base is
still an actual extraction. The selected field-call target must return a value
without tracked borrowed state; reference-returning fallback overloads receive
`GTI-S2022` before HIR. Ordinary reference/pointer dereferences gain no owning
capability from this rule. Stored lambdas remain read-callable and retain their
complete resolved closure identity; consumption does not permit capture mutation.

### Namespace Function Items

A bare namespace function name in a value context selects one eligible
non-generic, body-bearing GTI declaration. With no required signature, multiple
eligible declarations are ambiguous. Existing confined callable contracts and
managed-thread task contracts can instead select one exact matching target.
Semantics constructs `SemanticType::FunctionItem` from the selected
`FunctionId`, result, and parameter list; neither HIR nor a backend sees an
overload set or must infer which declaration the source intended.

The expression records a function occurrence for hover and definition, the
exact target, and read-callable capability. Its zero-state type is trivial,
transfer-capable, and share-capable. Ordinary value rules allow storage,
copy-capture, generic fields, and exact results without closure cleanup.
Function-item calls expand concrete value/read-only/mutable-reference packs
under ordinary argument matching. A callee-producing expression still evaluates
before the arguments even though its selected function identity is static.

Parenthesized construction resumes deferred value arguments in source order
before constructor inference, just as direct braces analyze value arguments.
The deferred flags belong to the current analysis, including concrete generic
reanalysis; an expression entry inherited from another analysis does not prove
the argument was analyzed here. Contextual array tails retain their selected
constructor parameter context. Ordinary direct function calls and the separate
named-native-callback conversion retain their existing resolution paths.

## Owned Managed-Thread Tasks

Concrete callable-entry matching expands substituted parameter packs before
testing the exact zero-argument signature. An empty pack is eligible; a
nonempty or unresolved pack is not. The rule applies equally to user-defined
callable classes and capability-qualified library erasure.
The compiler-owned inline polymorphic slot derives its concurrency facts from
the erased interface's required capabilities, not its empty source shell.
MIR verifies those facts against the concrete interface independently.

Selection of the trusted private thread-spawn declaration extends the existing
`Owned` callable boundary with
`CallableOwnedTransportKind::ThreadTask`; it does not recognize
`std::thread` or a public method spelling. The accepted value is one fresh or
explicitly moved exact `void()` or context-required `Result()` lambda or
nominal callable, or one contextually selected namespace function item. It
must be movable, transfer-capable, free of tracked
borrowed state, and invocable with no arguments. A typed result must also be an
owned, non-reference, non-pointer, transfer-capable value matching the private
result-handle type exactly. Every lambda capture participates in the same
recursive transfer facts used elsewhere; references, raw pointers, borrowed
carriers, cleanup-based denials, and nominal opt-outs fail before HIR.

For a generic source wrapper such as the source-defined `thread::start`, the
callable parameter contract records one owned thread-task destination only
when the exact parameter move feeds the trusted spawn operation. The ordinary
path-sensitive move checker supplies at-most-once transport. `GTI-S2084`
reports an invalid task or unavailable execution/target capability and adds
related information for the first structural transfer denial where one
exists. Semantics also records the exact private handle operations and spawn
call. For a concrete lambda this is its exact `LambdaId`; for a nominal
callable it is the unique public, non-generic, exact `void operator()()`
or exact context-required result declaration selected for the consumed
receiver, preferring consuming over mutable over read-only when those distinct
receiver forms exist. For a function item it is the already selected namespace
function instance. The selected identity, invocation capability, and exact
result type are snapshot-local semantic facts. Later phases neither reopen
overload selection in C++, infer callable shape from a host type, nor repeat
transfer analysis. A direct fresh class construction is accepted by the same
owned-value rule as a fresh lambda; a named task still requires one explicit
move.

A task or destination type that still contains an open type parameter (a
generic task class such as `std::async::detail::blocking_job<Result, Task>`
inside its generic definition) defers the transfer comparison: the generic
body is accepted and every concrete instance repeats it with exact types.
Because generic bodies are analyzed per instance, the execution-profile check
also runs on the instance: a trusted spawn reached while analyzing an instance
in a program without the concurrent profile reports `GTI-S2084` at the
program's call that requested the instance, never an internal error in a
later phase.

### Scoped-task type prerequisites

`SemanticVisitor::scopedThreadTaskShapeFor` is an internal preparation query,
not executable scoped-thread admission. It selects an exact safe `void()` task
entry and enumerates every supported stored reference as a resolved field path
with its exact reference access/type. It reuses structural capability analysis
with a confined boundary: a shared reference requires ordinary referent sharing,
and an exclusive reference requires ordinary referent transfer. Nominal nested
carriers and concrete generic substitution use the existing stored-dependency
path machinery. Ordinary transfer/share traits are unchanged. Owning erasure,
shared owners and synchronization storage retain their existing owned contracts;
the scoped query does not let those facilities hide borrowed dependencies.

The query preserves thread-affinity and unaudited-cleanup denials. Even an unsafe
positive assertion on the task cannot remove the separate requirements on its
checked referents. Missing dependency paths reject the shape rather than losing
the borrow. This result has no origin places, endpoint, or joining proof and
cannot authorize a spawn alone. The identity-bound private `thread_scope`
operation now resolves consumed concrete inputs into `ResolvedScopedThreadTask`
records: each exact field path is paired with its checked origin place and
access, and sibling accesses use ordinary place-overlap analysis. Read/read
sharing and disjoint projections are admitted; overlapping mutable access,
unconsumed tasks, affine referents and missing origins are rejected in semantics.
The concurrent profile and target thread capability are required. The call is
classified as a join failure-propagation boundary, not a recoverable conversion
of worker failures into its integer creation status.

This internal operation is not yet exposed through a public source wrapper.
Concrete pack-element origin retention, full invocation-loan endpoints,
verified MIR child accesses/join-all cleanup, and production adapters remain
implementation work. HIR preparation alone is not executable acceptance.
The public owned-thread boundary above is unchanged.

Composed borrowed locals may reborrow exact reference-formal entry permissions
without treating those permissions as competing loans. This applies to ordinary
constructor/function borrow mappings, not just scoped work. Only the exact
mapped reference entry is exempted when checking the new loan; unrelated local
children remain conflicts, and the composed dependencies continue to prohibit
parent mutation while the carrier is live. A primary origin from a mutable
reference formal retains that exact entry as its parent; independent fields
retain their own origins instead of being folded under that parent.

## Temporary Value Call Capabilities

`functionCallArgumentMatch` and operator resolution share the exact-then-temporary
viability tiers. `ResolvedCallInfo` and `ResolvedOperatorInfo` publish the selected
`ephemeralBorrowArguments`; HIR preserves them as `ReadTemporaryBorrow` inputs.
The producer proof admits passive scalar operations, plain-enum results and
ownerless string literals as well as aggregate temporaries. A temporary counted
text view also qualifies when its source producer and stored-borrow summary
prove stable external storage through the full expression. Unknown or transient
text owners remain rejected. The target proof
uses the temporary parameter index to exclude that parameter from every returned
borrow origin; a result retaining a different caller-owned argument is valid.
Untracked pointer-like results remain rejected. MIR independently rechecks the
producer, per-parameter result contract, full-expression obligation and loan end.
No backend reclassifies source expressions or selects overloads.
Fallible scalar producers arm their temporary obligation only on the MIR Invoke
success edge; lazy branches retain a hidden scalar slot and conditional cleanup.

Resolved ordinary method calls and class `operator()` calls retain a
`CallReceiverMode` alongside the exact selected target. The mode distinguishes
read-only and mutable source places, reusable values, consuming receivers, and
read-only or mutable borrows of a fresh temporary. Semantics alone classifies
freshness: ordinary construction, by-value GTI calls, typed macro result regions,
and value-producing GTI operators qualify for the bounded ephemeral-borrow
contract. A concrete self-contained macro result uses its checked expansion and
exact result type as producer authority, not an invented executable function
call. The ordinary selected-target confinement, parameter-specific result-origin,
linkage, access and loan rules still apply. Conditional and built-in assignment
results share argument materialization; lambda calls and copy/move construction
retain their separate receiver support. Reusable
targets remain non-static with non-borrowing results, apart from the existing
nonescaping read-observation exception. A virtual target, including an
override or interface implementation, keeps `CallDispatch::Virtual`: dispatch
selects the body, while the receiver role, result restrictions and
full-expression lifetime are the selected member's contract, which every
override shares. Transparent grouping
is ignored, while an explicit move from named storage is not fresh. Concrete
generic reanalysis repeats these checks using substituted
type and lifecycle traits. Expression value category and access remain
unchanged, preventing the receiver-only capability from authorizing general
mutable-place operations.

`freshTemporaryBorrowValue` extends the shared producer assessment for both
receivers and readonly temporary arguments to direct ordinary GTI
construction/calls producing a class with a nonempty proven stable
stored-dependency set. It reuses `storedBorrowDependencies`, the resolved producer
summary, and the existing stable-storage query. Native, virtual, unresolved,
or temporary-owner production fails closed. Multiple proven stable origins
do not themselves reject the immediate receiver. The selected method
cannot export a reference, tracked borrowed result, or untracked pointer-like
result. The stored dependency retains its producer-established access mode;
mutating the carrier shell never upgrades a shared external-owner loan.
Ordered call exclusivity retains that dependency through the complete
expression, including later arguments and operands. Unsupported immediate
receiver uses keep `GTI-S2081`, with the failed lifetime condition, selected
declaration, and a named-storage hint. LSP consumes these same semantic facts
and diagnostics without a separate receiver rule.

The existing passive shared-carrier `Value` receiver remains distinct: a
copyable carrier without active cleanup can observe multiple exact stable
read-only dependencies through an ordinary method with a non-borrowing result.
The stable-storage query also admits abstract caller-owned dependencies of
carrier parameters; `protectsStorage` describes storage accounting, not whether
such a dependency is valid.
It does not gain a mutable physical-shell loan. Receiver-argument exclusivity
and later-operand transient checks consume every stored owner dependency, not
only the producer's primary origin, so a conflicting second owner receives
`GTI-S2017` before MIR construction.

Ordinary methods and arithmetic/bitwise value operators can declare a
consuming receiver with trailing `&&`. Overload selection prefers this exact
capability for an owned movable value or explicit `std::move` receiver, never
for a named place or reference. Otherwise-exact reusable overloads remain
eligible. Consuming calls retain their full-expression owner and cannot return
a reference or tracked borrowed state; concrete generic instances repeat the
check. Virtual/interface signatures preserve the receiver qualifier.
`std::move(this)` is an explicit whole-receiver transfer inside a consuming
method: semantics records the exact receiver place and rejects overlapping
live loans, partial moves, and subsequent reads, writes, or implicit calls.
Implicit return movement does not infer this transfer from `return this;`.

Immediate moved-field calls retain storage in the consuming receiver for both
call operators and named methods. An owning-pointee accessor must directly
return one trusted unique-owner borrow or inline-polymorphic-slot read. Its
summary records the exact storage field and intrinsic, not the public wrapper
name. The retained anchor may be the consuming receiver itself or its writable
field-only path. Generic callable analysis defers an accessor result only when
this owning projection has already been proved, and concrete instantiation
rechecks the signature. Ordinary references gain no consuming authority.
MIR independently verifies the accessor body, anchor and one invocation use;
named retained calls reject reference and tracked-borrow results in semantics.

`ResolvedCallInfo::ephemeralBorrowArguments` separately records the exact
written argument indices that use the bounded call-only read-borrow fallback.
Candidate selection first resolves the ordinary exact tier and admits this
fallback tier only when the first is empty. Each recorded argument must be a
direct ordinary construction or by-value GTI call producing a concrete,
self-contained class/struct value; the selected parameter is exact read-only
`T&`, and the selected GTI definition's result cannot retain the loan. This
metadata authorizes only the selected invocation and leaves general expression
value category, access, and reference-binding rules unchanged.

## Concepts And Requirement Contracts

Concept resolution keeps two related representations because unary facts and
multi-type relationships answer different questions. `GenericConstraintSet`
is the compact set of primitive and lifecycle facts attached to one type
parameter. `RegisteredConcept::StructuralPattern` retains an irreducible
relationship plus the ordered indices of the concept parameters to which it
applies. Source concept composition remaps both forms through each concept
application; public concept names never become semantic enum cases.

Source member requirements add one general `ReadMember` relationship carrying
the member name, receiver/result/parameter types, receiver access, and explicit
unsafe-call permission. Both direct boolean queries and named concept leaves use
the same semantic signature check. Composition
remaps the arguments and preserves the name; disjunction must not merge facts
for different methods or erase an unsafe obligation. A compiler-private member
is admitted only under the call-admission rule of the requirement's member
token: direct queries and trailing-clause leaves record that trust
(`AppliedConceptRequirement::trustedMemberAccess`), and named-concept leaves
never do, so public concept satisfaction cannot depend on a compiler-private
member. Symbolic bodies can call a guaranteed exact member under its receiver
and safety contract, but concrete instance analysis must resolve the real
method before HIR. Query results become
ordinary boolean HIR/MIR literals, never
synthetic runtime calls. Neither the constant evaluator nor the backend decides
whether a type supports cloning. `std::clone` and vector element duplication
remain ordinary source-defined generic bodies and verified-MIR calls.

General expression requirements extend that query mechanism without adding
runtime expression execution. Their synthetic parameter and exact-result types
are resolved before an isolated semantic worker checks the ordinary AST. The
worker uses a speculative model delta, isolated flow/effect/query journals and
declaration-owned lookup; diagnostics become a failed requirement rather than
escaping as invalid executable HIR. General queries retain ordinary ownership,
access and unsafe rules. A reference result requires an explicit synthetic
parameter origin; other borrow-bearing result shapes remain unsupported. The
historical direct member shape still uses its exact signature checker.

`MemberRequirement::borrowedFrom` retains the source token. The isolated worker
checks the expression's exact place access and referent, then verifies every
resolved loan place against that borrowed parameter's declaration identity.
An owned parameter or mismatched origin cannot satisfy the query. Normalized
`ReadMember` facts carry the origin's ordered receiver/operand index alongside
the exact reference type; composition, disjunction and candidate deduplication
preserve it. Symbolic member/operator calls copy the origin and access into
their ordinary resolved call facts. Concrete instances still resolve real
declarations, so no synthetic target reaches executable HIR. Lowered requirement
records retain the origin parameter index for verification and inspection;
backends do not reconstruct ownership from the attribute spelling.

`writes_to` and `subscripts_to_mut` now compose these general borrowed-result
queries in source. Subscript policy also uses operator metadata to retain the
exact by-value offset parameter; neither public concept has a private binding.
Reflection uses canonical operator spellings, including both tokens of
`operator[]` and `operator()`, rather than only the leading punctuation token.

Sentinel comparison and distance policies likewise combine source declaration
metadata with ordinary expression queries. Their former private bindings and
symbolic cases are removed. Source range queries reuse ordinary endpoint
selection and checked loop analysis, rather than a private category-admission
policy. Overload
filtering retains source predicate failure details even when no primitive or
structural capability tag failed, so a rejected predicate reports its concept
contract instead of falling back to a generic no-matching-overload diagnostic.

Expression and predicate requirements run without the caller's program-effect
owner. A thread-local initializer can therefore query a concept with synthetic
parameters or inspect an in-scope local in a body requirement. Reading that
local in the executable initializer still diagnoses an automatic dependency.

Direct bound-operand operator/call shapes normalize to `ReadMember` facts with
the existing operator identity; direct type construction uses an internal
construction relationship. Only these bounded guaranteed facts admit
operations in an open generic body. Arbitrary compound expressions are concrete
filters, not inferred proofs of their subexpressions. The selected concrete
instance still resolves every executable call/constructor normally. Query
results from guaranteed free-function and member requirements carry
`ResolvedCallInfo::provisionalRequirement` until concrete reanalysis replaces
the signature with an ordinary target. The shared fresh-value query admits
such a result only after its concrete value type and absence of stored borrows
are established. This lets a required owned result compose with the existing
temporary read-borrow rules without recognizing library names. HIR rejects a
remaining provisional marker, even if other target fields are populated;
neither it nor MIR treats the open-body signature as executable proof.

A direct member query that moves its owned receiver retains an optional
operand move mask on the structural pattern and its expansion. Presence
distinguishes consuming calls even at arity zero. Only the move intrinsic
can introduce this fact. Named concepts, substitution, disjunction and
implication preserve both the receiver mode and the operand transfers.
An open body matches the exact moved call against those facts after ordinary
move analysis and records a provisional consuming receiver. This proof
grants no read or mutable capability. The existing concrete member selection,
MIR transfer and cleanup machinery own execution without extra runtime state.

Query recursion is bounded to 64 active checks. Re-entering the same in-flight query
with identical syntax, resolved argument types and exact type/value-generic
substitutions fails immediately rather than expanding a branching probe tree.
Isolated query workers and typed-macro selection probes inherit that active
identity stack without sharing mutable runtime flow or capture state. Changing
concrete generic arguments remain distinct checks within the existing budget.
Each root expression/predicate query additionally shares a 16,384-type-node
work budget across its isolated workers. It is charged before copying query
arguments or identities, bounding recursively expanding generic operator
requirements even when every nested query has a distinct type.

Forking a query worker copies the request session, whose bulk is the sealed
declaration catalog. Body analysis never edits a sealed catalog, so a worker's
copy is still identical to its creator's when the query ends: it returns to a
small idle pool on the creating analyzer. A synchronous query lends spare
copies to nested queries and staged constraint predicates. It returns
these copies when it finishes. Each predicate still owns its own flow
state, body visibility and semantic model. Sealed worker copies share the callable
records, their syntax index and frozen overload lists. The pool checks the
registry identity and catalog shape before reuse. A preamble resumed for
further registration gets independent records and rebinds its overloads to them.
While a nested unevaluated query suspends its caller, a worker with the
same sealed namespace view reads the caller's namespace indexes in place.
Each index takes a private copy on first mutable access. Local scopes, loop
evidence and static field state stay private. The worker releases the indexes
before the caller resumes. A staged worker that persists between evaluations
can join an existing loan only within that suspended owner's lifetime.
It copies private indexes because the caller may already hold writable
pointers into them. Registration and editor queries over published
snapshots keep independent copies.
The creator's catalog is only moved
aside, never copied, while the rest of the session is copied. The trusted facts
a query retains for the type parameters in its arguments are the caller's
proofs, not declarations, so they go to the worker session's
`queryArgumentConstraints`, which `constraintOf` reads beside the catalog's
declared constraints and nested workers inherit; writing them into the catalog
would carry one caller's proofs into the next query that took the copy. This changes no
query input, and every query is still evaluated: requirement results are not
cached, because distinct queries dominate (an unused `import std.json` forks
about 40 workers, none of them repeated). `FrontendWorkMetrics` reports
`semanticQueryWorkers` and `semanticQueryCatalogReuses`.

The nullary consuming-use concept is now a source expression query over an
owned synthetic binding and `std::move(binding)()`. Its compound shape remains
an opaque filter (not a fabricated borrowed `operator()` proof). Ordinary
deferred-call inference checks the actual generic body, and concrete reanalysis
performs invocation/ownership validation. Forwarding the identical requirement
retains its declaration identity. The former `OnceAction` structural binding,
checker and special diagnostic have been removed; the source concept supplies
its diagnostic guidance.

Constexpr Boolean-call leaves use existing constant evaluation. Trusted
reflection fact identity, including unambiguous transparent source wrappers,
can transport unary or exact relational proof. Other predicates filter viability
without inferring new primitive facts from arbitrary source code; their result
can be decidable over a structurally known generic declaration. Calls and
expression checks preserve their distinct kind,
ordered parameter/result type roles and source provenance in AST-free
`LoweredConceptRequirement` records; neither HIR nor the backend evaluates
constraints anew.

Bounded implication forwards identical opaque predicate leaves through nested
source-concept conjunctions as well as disjunctions. It compares declaration
identity and exact substituted arguments; it does not infer equivalence from
matching names or one observed result, nor assume one branch of an alternative.

Isolated query and staged constant workers preserve the declaration-bound
reflection type registry alongside their catalog snapshot. This lets generic
source predicates reduce computed metadata sequences without sharing caller
flow. Unary source concepts may annotate function and constructor parameters
inline: `GenericParameterInfo::conceptId` retains the full contract, the type
parameter scope imports its facts, and concrete admission rechecks it.
Comparison policy uses source metadata filtering plus ordinary expression
queries; no comparison concept binding or class-policy checker remains.
Primitive-category facts retain native value comparisons even when a source
requirement was written with reference bindings.
Cleanup and erasure policy can query independent semantic facts through
`has_active_cleanup`, `is_polymorphic` and the public-base type relation. These
queries read the existing recursive cleanup and resolved class/base facts;
they neither execute destruction nor create an adjusted object pointer.
The inline-payload concept is source policy over those facts and the existing
layout/ownership/concurrency predicates. Its former structural binding is
removed. The trusted polymorphic-storage primitive retains its concrete
admission check: metadata truth alone never authorizes a lifetime transition.
Lookup reflection derives its method sequence from the resolved `ClassInfo`
member set. The computed sequence reuses method metaobjects with the selected
declaration's exact substituted `dispatchOwner` and declaration index; it does
not flatten inherited methods into the original declaration-only sequence.
This preserves override selection and generic base substitutions while source
comparison and movement policies retain their declaration-level contracts.

A function or constructor's trailing clause is resolved once into
`AppliedConceptRequirement` records containing the selected `ConceptId`, AST
application, and exact semantic type arguments. Arguments may be visible
non-pack parameters, closed concrete types, or dependent compounds.
`resolveRequirements` first forms the complete application identities and
types, then validates the written arguments within that same clause's ordinary
guaranteed-fact scope. This makes conjunction order irrelevant without assuming
facts from only one disjunction alternative. Invalid and unknown arguments
still receive ordinary type diagnostics; concrete admission is rechecked.
Only dependent applications supply provisional admission facts; a closed
clause assertion cannot replace a closed argument's actual capabilities.
During symbolic body analysis, a
requirement scope contributes unary facts to ordinary constrained operations
and supplies synthetic exact operator or callable candidates for the bounded
structural relationships. Unary and binary callable concepts compose source
expression queries over read-only, mutable, or consumed receivers and borrowed
or consumed arguments. Query facts retain the exact operand/result types and
access contracts; alternative argument forms do not invent a common receiver
or borrow proof. Iterator-aware callable policies query the complete ordinary
`function(*position)` expression in source. Range callable policies compose
`input_range` with a source iteration query over the actual loop-bound element.
This preserves the ordinary loop's local materialization of value-producing
iterators before a callback borrows the element.
All former private callable concept bindings and their duplicate signature
admission paths are removed. This is semantic proof, not text-based
operator guessing. The AST application is retained for source-facing
diagnostics and tooling occurrences.

An iteration requirement retains an ordinary parser-lowered `RangeForStmt`
whose body is empty or contains only `static_assert` checks, and analyzes it in
the same isolated query worker. Its
synthetic bindings are local even when the query is declared at namespace
scope. The source range expression supplies lexical occurrences; exact element
bindings are checked against the resolved iteration record, not an implicit
conversion. A direct borrowed range normalizes to a general iteration fact
with element/access information. It grants no executable call target; concrete
instances recheck the real loop. Unsafe or compound-range queries remain
concrete filters when they cannot supply a safe direct operation proof.
An iteration fact alone never proves additional body assertions. Those checks
reuse ordinary static-assert analysis against the actual element binding; their
nested requirements are unevaluated. Types referenced only in body checks are
retained as query arguments for substitution, and the AST clone preserves the
original body within the parser-lowered loop. No new runtime loop or separate
constant-execution rule is introduced.
The lowered boundary records an explicit iteration requirement kind: its
element slot is not an escaping reference result. The former private input,
exact-element and mutable-range bindings and duplicate endpoint checker are
removed; the actual loop semantics and synthetic open-body carriers remain
compiler-owned.

Simple expression requirements retain an unknown result in open-body facts;
they do not turn a potentially owned result into a fictitious reference.
Inferred checked-reference requirements additionally retain exact access and
the named borrowed-input origin while leaving only the referent unknown.
Conjunctive exact-result facts refine compatible weaker facts without creating
extra overloads or discarding differing origins/unsafe obligations. An unresolved
compound expression is not evidence of validity: concrete instances must resolve
it, and a query cannot manufacture proof from its own requested operation.
Lowered metadata distinguishes inferred expressions from exact-result and loop
queries, with a resolved void placeholder rather than an executable unknown type.

The source iterator policies use these general queries and declaration metadata.
The size policy uses ordinary call analysis, including the existing checked
fixed-array size operation. All private concept binding registries are empty;
the compiler still owns general category/lifecycle/reflection facts and checked
operation/loan authority, not standard-library policy or public concept names.

Registration-time constraint diagnostics use the canonical semantic type
printer with a read-only lookup into declaration-owned generic parameter
records when completed model rows are not available yet. The reporter consumes
that spelling operation without owning proof or registration state; it does
not manufacture incomplete `FunctionInfo` rows to obtain a parameter name.

Unary structural annotations on class generic parameters reuse those same
applications. Their concept resolves after `resolveConcepts`
(`resolveDeferredInlineConceptConstraints`), which then publishes the atomic
facts to the parameter's record; until then only `conceptId` is set, and
argument checks already go through it. The parameter's resolved `conceptId`
remains the concrete class-argument admission contract; each symbolic type-parameter scope also
publishes its application in the ordinary requirement-scope stack. Constructors,
methods, field initializers and destructors therefore see the same guaranteed
member facts and unsafe-call obligations as a trailing clause. The paired type
scope owns the application's endpoint, including isolated instance analysis.
Concrete parameters do not receive assumed applications: type resolution checks
their actual member signatures before HIR can select an instance.

Call or construction viability substitutes concrete type arguments into the same records and
checks both unary and structural facts. Concrete generic reanalysis then
resolves the real operator declarations in the instantiated body, so HIR sees
the selected `FunctionId` rather than a compiler capability or unresolved C++
operator. Requirement failure filters a candidate but does not rank viable
candidates or change the exact-overload identity rule.

The current structural checks are deliberately identity- and shape-based:
iterator movement/read/write relationships, exact domain-value operators, and
callable expression queries. An unannotated result requirement demands the
requested owned non-borrowed type: the selected call's reference return or
borrow origin cannot disappear merely because expression analysis exposes its
referent type. Reference results instead require an explicit checked-origin
contract. Source callable policies try named read-only and explicitly consumed
argument forms and compose read, repeatable mutable, and owned receiver queries.
A callable with an ambiguous borrowed form can qualify through an unambiguous
consumed form; the ambiguous invocation itself remains an overload error.
Concrete
reanalysis still selects one exact lambda or `operator()` target and retains
its identity and capability in HIR/MIR. Adding a relationship requires one new
irreducible semantic question and a source-defined public client; it must not
be implemented as a public-name case or backend expression probe.

### Protocol Concepts And Conformance Blocks

A concept with a body ([ADR 028](../decisions/028-protocol-concepts.md))
resolves to `RegisteredConcept::protocol` state:
- its associated names and each member's independent generic parameter
  identities/constraints, in declaration order;
- its operations' signatures, in the concept parameters' space.

While the operations are typed, each associated name maps to a projection of
the parameters. The concept has no atomic or structural facts, so an inline
constraint cannot express it and is rejected. The concept's name and
associated names are also recorded in the `SemanticModel`, so the type
printer spells a projection as `C<A, B>::name`.

**Parser desugar.** The parser rewrites each `for concept` block into a
namespace whose generated `__gti_conformance_<digest>` name no source can
spell. The digest is derived from the concept application's tokens, so it is
stable across compilations and distinct per block. The namespace holds:
- the `ConformanceDecl` itself;
- the block's functions, as ordinary generic functions over the block's
  parameters.

Every function also carries a requires clause naming the block's own
application, under a generated `requires` keyword. Each existing declaration
and lowering pass therefore sees ordinary namespace functions. HIR enqueues their
instances from ordinary `ResolvedCallInfo` records, MIR lowers them like any
generic function, and the C++ backend names them by the existing instance
identity, which includes the generated namespace.

**Registration** happens in three stages before the catalog is sealed:
1. `registerConformances` runs right after concept resolution. It resolves
   the concept from the block's enclosing namespace, then checks each
   argument's pattern shape, that every block parameter appears, ADR 020
   package coherence over the concept and every pattern's top-level type, and
   overlap with earlier blocks. Overlap unifies two blocks' patterns
   position by position: a union-find over both blocks' parameters, where
   each class may hold one closed type. Patterns are flat, so parameters only
   ever bind closed types or each other, and no occurs check is needed. It
   records each `using` type in the block's parameter space. A block with
   missing or extra associated types still registers, so its operations are
   still checked and its uses do not report a second error. This stage needs
   only the identities of the block's written types, not their validity.
2. `bindConformanceOperations` runs after namespace symbols exist. It selects
   each operation's function from the generated namespace and compares both
   signatures in the block's parameter space, with projections of the block's
   own pattern resolved to its types.
3. `validateConformanceTypes` runs when the lexical body walk reaches each
   block, as type aliases also validate at their lexical positions. Every
   block is already registered and each class's members and lifecycle are
   recorded; preceding constexpr definitions are now available to execute
   source-defined constraint predicates. It validates patterns and `using` types once,
   whether or not the block registered. A concrete type's constraints and a
   projection through a block declared later are therefore decided as in any
   other declaration. The restated requires clause on each block function is
   resolved for its body but not validated again, so a pattern problem
   reports once at the block rather than once per operation.

`SemanticCatalog::conformances` is copied into instance-analysis snapshots and
included in the instance-reuse fingerprint.

**Selection.** `matchConformance` canonicalizes concrete arguments and
returns the block whose patterns they match, position by position, with the
block's parameters bound from the class arguments. A repeated parameter binds
on its first occurrence and must agree at the others. Satisfaction of an application of a concept with a
body first uses the ordinary forwarded proof from active requirement scopes.
Otherwise it requires a matching block whose parameter constraints hold for
the binding.

**Projections.** A dependent `C<T, U>::name` or `C<T, U>::family<A, B>` is an opaque `TypeParameter`
with no parameter identity. It carries `projectionConcept`,
`projectionMember` and a single ordered argument vector: concept arguments,
then family arguments. The concept's declared arity separates the two; the
same argument traversal therefore preserves substitution, equality, hashing,
generic instance identity and nested applications. `ProtocolConceptSpelling`
retains that arity for tooling. No backend type constructor is introduced.
`substituteType` substitutes the arguments, and
`selectExactClassSpecialization`, which ends every type resolution and
substitution, reduces the projection once a conformance matches its owner arguments. Reduction
binds both the conformance parameters and the family's own parameters by
identity. Parameter names may differ between declaration and implementation;
their arity and resolved unary constraint identities must agree. A family's
target is checked in its own parameter scope, including its declared input
constraints. Result capabilities are never inferred for an opaque projection.
Reduction rejects active identical projections, limits the active stack to 64
and cumulative type-node work to 16,384, and propagates unresolved nested
results. This also bounds branching or expanding recursive aliases.

Namespace/class aliases can request a protocol's declaration contract while
ordinary alias dependencies resolve, before conformances register. Their
retained projections are resolved again in the alias's declaration scope once
the conformance catalog is complete. This refreshes the registered alias,
semantic type record, class member lookup and visibility together, before
class/callable publication; HIR never repairs a stale alias or substitutes its
own interpretation of a family. Nongeneric classes and concrete generic class
instances therefore share the same normalized alias contract. Their
conformance checks remain deferred with other alias constraints until the
lexical validation walk. Applications publish tooling type-use records at that
point, so hover sees the resolved type rather than an early opaque placeholder.
The ordinary reference-alias restriction checks resolved projections and
concrete class substitutions too; a family cannot hide a checked reference
inside an otherwise ordinary namespace or class alias. Associated definitions
and explicitly borrowed function results retain their existing reference rules.
Protocol signatures likewise publish their type uses from the completed
catalog. Associated member declarations, definitions and uses share the exact
contract symbol; each family's input binders retain separate declaration IDs.
The conformance reuse fingerprint includes the family's binder and constraint
identities as well as its target type.

Inside a block's function, a bare associated name and a projection of the
block's own pattern resolve to the block's `using` type, mapped onto the
function's copies of the block parameters.

**Operation calls.** A concrete `C<X>::operation(...)` resolves its callee to
the selected block function's symbol, binds the block parameters as explicit
type arguments, and then follows the ordinary single-overload call path.
Through `requires C<T>`, a generic body checks arguments against the declared
signature and records a symbolic call; each concrete instance resolves the
real function.

## Transfer And Share Facts

`SemanticTypeTraits` is the single authority for the independent
`transferCapable` and `shareCapable` facts. Scalars and enums are positive;
arrays, ordinary classes, concrete generics, and read-only callable
environments compose their component facts. References,
stored borrowed state, string views, and raw pointers are negative in the
initial profile. Compiler-owned unique-owner and storage types recurse through
their element type by identity rather than wrapper spelling.

Nominal classes use a cycle-aware greatest fixed point, so an owning edge such
as `unique_ptr<Node>` does not make `Node` fail merely because the query is
recursive. A destructor with a source cleanup body suppresses both automatic
facts; an explicitly defaulted destructor remains structural. The
class-owned policies `Denied`, `Required`, and `UnsafeAsserted` represent safe
opt-outs, interface requirements, and explicit unsafe positive assertions;
they are retained in `ClassTypeInfo`, while each concrete expression, binding,
lambda, and HIR class instance carries the effective facts. Generic parameter
queries consume the compiler-bound `transferable`/`shareable` constraint bits.

`GTI-S2059` owns unknown, misplaced, duplicate, and conflicting declaration
policies and failed interface implementation proofs. The implementation type
name is the primary span for a failed proof and the declaring interface
attribute is related information. The backend never recognizes capability
attributes, public concept names, or standard-library wrapper names.

`TargetInfo::executionProfile` is resolved by the direct/project driver before
frontend entry and copied into `SemanticModel`. During variable analysis, the
concurrent profile requires every namespace global and class static field to
be immutable and to have a share-capable resolved type. The check consumes the
same recursive `SemanticTypeTraits` facts as generic constraints, so aliases,
concrete generic instances, raw pointers, explicit nominal
policy, and internal linkage do not create alternate paths. `GTI-S2060` uses
the binding name as its primary span and, for nominal state, relates the first
explicit opt-out, base, stored reference, or structural field that prevents
sharing. The profile-independent active-cleanup check described below precedes
this policy and suppresses a duplicate `GTI-S2060`. The single-threaded profile
bypasses only the concurrent check. No backend or public wrapper spelling
participates.

Ordinary static members of generic classes remain rejected by `GTI-S2039`,
apart from exact registered collection-protocol hooks. Implemented qualified
generic type-member paths do not establish a general static callable/storage
contract. A source-qualified call to a hook through a concrete generic class
is still an ordinary static member path: its `GTI-S2039` is reported at the
member before the owner instance is analyzed, so an unrelated error inside a
library instance cannot mask the path rule. Concept-protocol invocation uses
its separately resolved operation target. The concurrent-policy path suppresses a redundant `GTI-S2060` only
under that existing rejection. Lifting the generic-static restriction must remove the
suppression and apply the same immutable/share-capable rule to each concrete
generic static identity.

## Place And Ownership-State Authority

M-OWN-01 adopted one value-owned `PlaceKey` and an exhaustive equal,
directional-prefix, disjoint, or may-alias relation in
[`place-and-ownership-state.md`](../plans/archive/place-and-ownership-state.md).
Semantics owns source place formation, call-origin substitution, ownership
events, source control-flow state, and diagnostics. This preserves ADR 001 and
keeps ownership diagnostics available before concrete-instance lowering. HIR
must carry the accepted concrete key/event; MIR later verifies the same finite
ownership-state transfer over executable CFG joins and backedges.

M-OWN-02 implements the directly owned fixed-array slice. The semantic model
records value-owned `PlaceKey` and `OwnershipEvent` facts for reads, moves, and
reinitializations. Resolved fields use `SymbolId`; an in-range evaluated
constant array index is an exact projection; and each dynamic index evaluation
gets a selection identity but remains may-alias with every element. The shared
relation drives projected move state, loan overlap, branch joins, and loop
backedge checks. A private `SemanticPlace` remains only as analysis-time source
recovery and is converted to the shared value before it becomes durable
semantic data. Raw addresses and opaque results still receive no guessed
checked-loan provenance; optional raw auditing retains separate origin
evidence without manufacturing checked references or lifetime guarantees.

A `SemanticPlace` root points at the `Symbol` stored in the current lexical
scope stack, and an assignment resolves its target place before analysing the
assigned value. Expression-level flow joins (`&&`, `||`, `?:`) and the
`mergedValueStates` scratch restore operand states through
`restoreScopeState`, which assigns each surviving binding in place instead of
replacing the scope maps. A nested logical or conditional value therefore
cannot free or re-key the root that the enclosing assignment's loan-conflict
check, reinitialisation and ownership event still read.

Plain member assignment records the same exact `Reinitialize` event as local
and indexed assignment, including the field's previous availability. Checked
arrow access retains the owner/dereference/field key; restoring the field can
therefore make the whole owner movable again in both semantics and MIR.

A resolved non-static instance field always forms a receiver-rooted `PlaceKey`
with a field projection, whether the source spells `field` or `this.field`.
Borrow-return validation consumes that resolved identity, so lexical locals and
parameters that shadow a field remain symbol-rooted and independent. HIR
canonicalizes the unqualified field value to the same implicit-receiver member
access used by the explicit spelling; MIR therefore retains a `This` root for
direct reference returns, stored-reference construction, and calls made on the
field.

For a by-value direct stored-reference parameter, the semantic entry loan also
retains the exact resolved `SymbolId` of the class's designated reference
field. HIR and MIR carry that fact directionally so MIR verification can bind a
returned runtime place or carrier value to the same formal dependency; later
phases do not infer the field from its type or emitted representation.

Stored carriers generalize this to a set of reference-bearing field
paths and checked owner places. `BindingDependency::additionalDependencies`
retains the remaining places, access modes, storage protection, and entry
field paths alongside the original primary dependency. Every constructor
binds each borrowed field from an exact parameter; resolved construction/call
records preserve the complete supplying-parameter set. Every owner participates
in conflicts, argument exclusivity, escape validation, and the common carrier
endpoint. Copies alias the whole set only when the carrier's state is copyable
and every retained dependency is shared; moves transfer its shell and complete
dependency set. Shared projections retain the full set conservatively. This
rule applies equally to unrelated source-defined carriers and source-library
views.

Shared and exclusive fields may coexist without a cardinality limit. Each
exclusive origin retains its own access mode and suspended-parent relationship;
only conflicting overlapping places are rejected. Declaration analysis requires
exact constructor parameter-to-field bindings. Field-wise return summaries
identify the result field, receiver or parameter, source field path and access
mode; body analysis validates that inferred summary against actual returned
origins. Selected reference accessors do not inherit an unrelated first field's
permission. Forming a reference selection in a switch arm records a use of its
parent authority and that parent's ancestors, so the carrier's dependency
stays live while the arm forms its selections even when it never reads a
selected binding. Likewise, an arm that binds payloads of an observed subject
reached through a reference (a reference local, or a reference-returning call
that names no place) records a use of that reference's authority and its
ancestors at arm entry, because its extractions read through it; an arm over
a named owned place records none. An observed payload subject must have the
stable borrow storage a reference initializer needs (`GTI-S2017` otherwise).
Concrete generic reanalysis substitutes these same facts.
Lifecycle traits reject copying any exclusive path, and transfer preserves all
parents until the final child/carrier endpoint. Custom destruction,
when present, extends the dependency endpoint through cleanup; it does not
change the origin or access mode. Globals/captures, dependency reseating,
dynamic origins and ambiguous return provenance remain outside this bounded
graph.

A reference returned from an ordinary receiver's owned field or owned storage
protects the receiver's physical storage separately from its external stored
dependencies. Exact stored-reference-field returns instead preserve the
selected external referent. Field-origin summaries distinguish these cases,
including single-path carriers; a type merely containing borrowed state is
not permission to replace its shell origin with its resource dependency.
An exact field-origin path can extend beneath a stored external reference.
An unambiguous nonvirtual accessor relay composes that path, and independent
body analysis checks its actual return. Composition respects the callee's
checked contract: an accessor into receiver-owned storage exposes the receiver
as owner, not an implementation-private field or allocation path. The same
physical-storage classification governs mutable reference initialization;
a read-only external dependency does not make a separately owned field
read-only. Returning through a reference alias
uses the selected stored dependency, not the alias's separate physical-shell
loan. A projected referent retains its exact suffix instead of becoming an
alias of the whole external owner. Dynamic, ambiguous and recursive declaration
provenance remain conservative.
Ordinary recursive reference-returning functions can still relay their one
declared parameter origin through safe owning accessors. This needs no
recursive allocation-path summary: each call protects its checked origin,
and body analysis validates the returned reference against that contract.
The selected referent and protecting root remain distinct in MIR. Owner
reset, movement and unlinking conflict with the retained root loan; arbitrary
raw-pointer reachability does not establish an owner dependency. The
`tests/ui/borrow/origins/` owner-chain regressions and `owner_chain_runtime` example cover
both shared and mutable recursion, invalidation and escaping-reference
rejections, return-loan verifier mutations and native cleanup.
Synthesized range dereference retains the selected physical range-storage loan
before composing field mappings. Its transitive resource dependency remains
separate; borrowing an element cannot be substituted with borrowing the resource
that supplied the container's allocation.
Moving a cleanup-bound carrier updates flow availability and hands its
dependency summary to the new carrier; MIR lowers earlier reference uses
against the original shell from its own loans.

A direct by-value return of a nested copyable shared view records the exact
receiver field prefix and the result-relative reference path. Copying that
view creates independent shell storage while retaining its external referent.
This is distinct from returning a reference to the field, which also protects
the enclosing shell. Concrete field identities, not public type names, select
the rule.

Addressable namespace bindings and non-generic static data members use the
same symbol-rooted place whether their source spelling is qualified or
unqualified. Function-local borrows from that storage therefore participate in
the ordinary loan-conflict analysis and lower to exact HIR/MIR symbol places.
Function borrow-summary resolution uses a separate declaration registry for
namespace storage because summaries precede lexical body analysis. It resolves
each storage type using the names visible from the declaring source unit,
including the element type of a namespace-scope array. It reuses
the eventual tooling `SymbolId` without publishing the variable into ordinary
lookup, so this support does not make namespace variables forward-declarable.
When every return in a free/static function resolves to one identical global
or static root and projection path, the summary records `Global` plus that
exact place. Calls substitute the same place directly instead of deriving an
owner from a receiver or argument.
This does not introduce program-wide move-state inference: consuming global or
static storage with `std::move` remains rejected because its initialization
state is not locally provable.

## Lifetime Contracts

Semantics owns lifetime syntax and signature contracts (RFC 0004). It resolves
`lifetime` binders and their scopes, and rejects shadowing and kind mismatches.
For each declaration it normalizes one lifetime contract: the named and elided
regions of its parameters, receiver and result, the well-formedness bounds a
written type implies (`T&<a>` requires `T: a`), and explicit `outlives`
requirements. Contracts come from signatures alone, never from bodies. A
signature without lifetime syntax uses elision defaults: an elided result
borrows its sole borrowing input or a method's receiver; with several
borrowing inputs a reference or borrowing-carrier result is ambiguous
(GTI-S2017, as Rust's E0106), for functions and lambdas alike; with none it is
implicitly `static`. Several read-only inputs of a function-pointer signature
form a union contract. A contract normalizes to return suppliers,
stored-reference carriers and receiver suppliers. The former
`[[borrowed_from]]` attribute was removed; a written one is a parse error, and
`tests/borrowed_from_equivalence_test.py` keeps each of its contracts' lifetime
spelling working.

Inside a function body, semantics erases lifetimes. It publishes no
per-expression supplier, origin or region inventory for HIR or MIR to
reproduce. Type relations compare erased shapes and record any lifetime
relationship as a constraint on the declaration's contract. Body-local
lifetime validity belongs to MIR ([MIR](mir.md#body-local-lifetime-validity)).

## Loan Flow

Borrows are checked on MIR, not here: by the [borrow checker with
lifetimes](borrow-checker.md), or under `GTI_NATIVE_BORROW_CHECK=0` by the
[earlier one](mir.md#body-local-lifetime-validity) (RFC 0004). MIR derives every
loan, its parent, carriers and end points from its own places, and semantic
analysis has no loan: no loan identity, loan registry, carrier list, use, region
or end point exists in the semantic model, and `BindingInfo` and the range plan
carry no loan field. Semantics still owns signature checks and the borrow-origin
rules below; persistent-storage borrows across calls and the raw audit's
live-borrow finding are MIR's.

What those origin rules read is a per-binding dependency summary,
`BindingDependency` (`src/compiler/semantic_analyzer_impl.h`), private to
semantic analysis. A binding that retains a borrow holds one in
`Symbol::retainedDependency`: its kind (a `Reference` to a place, or the
`StoredValue` owner a carrier's stored references designate), the owner place,
access, storage protection, lifecycle bound, entry facts, designated field
path, alternative conditions, additional dependencies and an enum-payload
reference selection. Two links are summaries too: `parent`, the dependency
that was reborrowed, and `storedDependency`, the carrier group a reference to
a borrowed-state carrier reaches. A concrete parameter pack keeps one entry
summary per element in `Symbol::packElementDependencies`.

A summary is an immutable value. It names the binding that formed it
(`binding`) and the body that did (`body`, from `LoanFlowState::body`); a
builder that must add a stored dependency, additional dependencies or a
selection does so through `refineBindingDependency` before any other code
reads the binding. A copy or a move of a carrier, and a view of the same
dependent text, hold the same value (`shareBindingDependency`), which only the
forming body does: an enclosing body's summary stays with that body's
bindings. Nothing compares summaries by address. `sameBindingDependency`
is value equality; a branch join keeps a binding's summary when both arms
agree by value, raw-pointer origins and `SemanticLoanDependency::parent`
compare the same way, and a consumed switch subject's handoff matches its
group by value. `SemanticLoanDependency::parent` is the only place a summary
appears in a model type. It is opaque outside semantic analysis: HIR copies
dependency sets without reading it, and MIR never sees it.

`retainedDependencySource` maps an expression to the summary it reads through,
with the selected dependency when a field path or a borrow-field contract
names one. The decisions that used to read a loan record read that result:
the reference-return origin proof (`Returned reference must derive from
...`), stored reference selection and payload patterns (`GTI-S2067`),
dependent text payloads and stored-borrow initialization (`GTI-S2045`), the
read-only upgrade and reborrow rules of `recordRetainedBorrow`, and the
dependency sets `storedBorrowDependencies` publishes.

Facts that outlive the loan flow are kept apart from it. `BodyFlowState`
(beside `LoanFlowState`, saved, reset and restored at the same points) holds
`deferredGenericFlow`, which gates the `GTI-S2031` missing-return, the
`[[noreturn]]` and the consuming-reference-result checks, the synthetic early
return sets of prefix `?`, and the captured-text locals, flows and escapes that
`finalizeCapturedText` decides; each body finalizes captured text before its
loan flow. `Symbol::retainsDependency` records that a binding holds a borrowed
dependency, so `classifyExpression` chooses owner-dependent text information
without reading a summary. `validateRetainedBorrowOwner` rejects a
retained borrow of foreign storage (`GTI-S2054`) before a summary is formed.

Retained-borrow diagnostics read binding facts.
`validateSelectedReferenceReborrow` rejects a projected or consuming alias of a
reference selected from an enum payload (`GTI-S2054`): `Symbol::selectedReference`
marks the payload binding and each same-referent reborrow of it, and
`semanticPlace` supplies the projection. `validateReferenceBinding` reports a
read-only loan upgrade (`GTI-S2017`) when a non-mutable initializer is reached
through a local reference binding or through a field or element of a local
borrowed-state value; its note points at that local's initializer. A
parameter, the receiver or plain owner storage gets the ordinary
mutable-initializer diagnostic, and a reference to the carrier object itself is
a shell reference, not an upgrade. A composed value with an unowned dependency
is rejected once, by `validateStoredBorrowInitialization` (`GTI-S2045`), and an
unaddressable reference initializer by `validateReferenceBinding`. The loan
flow adds no diagnostic of its own when such a value takes no loan, or when a
borrowed-state local retains a mutable reborrow; MIR checks that reborrow's
exclusivity.

Global and local loan-flow places use the same analysis-local domain. HIR
qualifies those places with its concrete snapshot/body identity; qualifying
only global dependencies during semantic conflict checks would incorrectly
make every local carrier potentially alias a global owner.

A move hands the source binding's summary to the new carrier and clears the
source, unless the move is path-conditional; a read-only copy shares the
summary, while a mutable stored carrier cannot be copied. A returned carrier
re-establishes its exact dependency in the caller rather than inventing a new
root. Uses, endpoints and suspension are MIR's.

A value whose class type has no borrowed state can still carry one owner
dependency at a direct text field. Constructor and
designated-construction selection mark the call `dependentTextPublication`
and record a `BorrowedFieldOrigin` from the dynamic argument to the field.
They do not record a complete dependency set: like a dynamic view, the value
uses the binding-summary model. Its expression traits carry the borrowed state,
and its binding's `StoredValue` summary designates the field and names the
argument's owner. A copy shares that summary, a move hands it over, and
a read of the designated field yields an owner-dependent view. `noteTextDependentValue` records
the use for signature publication and async task checks. Returning a value
requires a supplier for each dependent field, including in bodies that
are never instantiated. A shared reference and the sole view field of a
class can name the same class lifetime. The constructor then publishes the
reference as its supplier. MIR checks that store against the named binding.

Local stores, captures and calls use MIR loan and retention checks.
`constructionKeepsPublishedText` selects the direct field relay for passive
construction. Other constructors publish receiver effects through MIR.
A forwarded pack still needs a checked destination for in-place construction.

A function in a field-contract scope (`textFieldContractScope`) tracks the
text fields of its formals and receiver for relays. Such a scope is a
non-generic, non-virtual GTI function or method body, including a method of
a generic class, outside lambdas, constructors and destructors. The ownerless
obligations it used to infer for callers (`FunctionInfo::ownerlessTextFields`
and `ownerlessTextParameters`) are retired:
`requireOwnerlessTextParameter` and `requireOwnerlessTextField` record
nothing, and a store of a formal's text is checked as a borrow by MIR, whose
store summary tells callers what the function keeps. The bookkeeping below
still decides relays; where it says "requires", no obligation results.
Inside the scope:
- A text-field read through a formal, `this` or an implicit member of a
  publishable class is an owner-dependent view.
- A sink, or a return that the function's field-sourced result does not
  name, calls `requireOwnerlessTextParameter` on the (formal or receiver,
  field); it records nothing, and MIR checks the store or return as a
  borrow.
- Each other use of such a formal is noted like a dependent value. A field
  read consumes it. During each finalization, whole uses of the same formal
  share one field enumeration. It collects the direct text candidates in one
  pass and checks the owner's borrow traits once if any candidate exists.
  `recordTextFieldCall` forwards a formal that is passed to
  an in-scope callee's formal or receiver of the same class.
- In a generic class method's open analysis, a read of a type-parameter
  field of the read-only receiver or of a contract formal
  (`conditionalTextField`) records the requirement on that field directly
  (`noteConditionalTextFieldRead`). Only a return among
  `conditionalRelayReturns`, which hold when every return yields the same
  such field of the receiver, is exempt. The requirement binds only instances whose field is
  text: `analyzeFunctionInstance` keeps the open requirements whose field is
  a direct text field of the instance, and HIR and the contract proof carry
  those.
- Relays of a generic class method are decided for the receiver's concrete
  class. A call computes `dynamicTextReturnBorrowSummary` and
  `textReferenceReturnSummary` on its concrete callee, and so does the
  instance analysis, so an instance whose field is not text keeps no borrow
  summary. Only the reference relay is also recorded on the open declaration
  (conditionally, for a type-parameter referent): a call reads it where its
  result is a reference to text, and it lets `recordTextFieldCall` relay a
  dependent receiver before the concrete callee exists.
- `finalizeTextFieldContracts` visits each unconsumed use; it records no
  requirement.

A return of one such field publishes a field-sourced result in the shared
summary instead of a requirement: `returnBorrowOrigin` is Argument or
Receiver and `returnBorrowFields` holds one `BorrowedFieldOrigin` whose
`sourceFields` is that field, the shape of a returned `T&` field.
- `predeclaredTextFieldSource` proposes it before bodies, beside
  `storedTextViewRead`. It follows a helper or method that returns a field of
  a formal it is applied to, so `return first(t);` composes.
- `dynamicTextReturnBorrowSummary` publishes it only when every dependent
  return names the same field. Beside a whole-origin source or another field,
  the read stays an ownerless alternative under a requirement, as before.
- At a call (`fieldSourcedTextResult`), the result is dependent when the origin
  argument or receiver is a dependent value designating the field, or a
  contract formal of the caller; `storedBorrowDependencies` maps the
  designated retained loan onto the result. Otherwise it is ownerless.
- `ownerlessTextForwardingField` treats such a call on a caller's contract
  formal as a read of that formal's field, so sinks, relays and returns
  compose through it.

`dynamicTextReturnBorrowSummary` summarizes recursion as a least fixpoint over
each set of mutually recursive functions. `TextRelaySources` records what the
returns read: their direct origins, their contract-formal fields, and whether
any provenance is unknown. These facts only accumulate.
- A recursive call (`recursiveRelay`) reads the summary computed so far
  through its arguments and receiver. It is ownerless while that summary has no
  dependent return, and otherwise maps as a completed summary does.
- The first function of a set to be evaluated repeats its returns, with one
  evaluation of each other member per pass, until no summary of the set grows.
  A summary that read an unfinished one stays provisional until then. One query
  caches its complete summaries until it returns, keyed by declaration, so a
  generic instance's call through its open signature reads the instance.
- A recursion that relays one origin or one field at every depth relays it. A
  recursion that permutes formals reaches two origins or fields and relays
  neither.
- A call to a function outside the set keeps the existing rules. A completed
  ownerless summary still reads as unknown provenance there, so a relay beside
  an ownerless call is not proposed.
- Body analysis validates every return against the published summary, so a
  recursive call is checked under the contract it assumes.

A payload construction publishes a dynamic text argument the same way:
`ResolvedPayloadConstructionInfo` carries `borrowFields` (result field = the
payload's symbol) and `dependentTextPublication`, and no complete dependency
set is recorded for it.
- `textFieldOwnerDependency` gives the argument's sole named owner. A second
  dependent payload, a temporary owner, or an enum with borrowed state or open
  type arguments keeps the storage error.
- The text-dependent value helpers (`textDependentType`,
  `isTextDependentValue`, `textDependentFields`, `storedBorrowDependencies`,
  local retention) accept a payload enum as they accept a class. The
  retained StoredValue loan designates the payload symbol without a variant
  condition: a dependent value cannot be reassigned, so its alternative is
  fixed.
- A non-consuming `switch` subject consumes the value for confinement.
  `dependentTextPayloadDependency` finds the subject's loan when it designates an
  arm binding's text payload; a by-value binding then carries that loan and
  records it as its retained loan, as a local initialized from a published
  field read does, and an `auto&` binding is `GTI-S2045`.

Publication flows through payload-enum fields at a path `[field, payload]`:
- `ownerlessTextConstructorInputs` also recognizes, from declarations, an
  initializer `field(E::v(formal))` or `field(E<T>::v(std::move(formal)))`
  whose enum, resolved in the class's namespace, is the field's type. Each
  text payload a formal fills is a `ConstructorTextInput` with its payload
  symbol. While the constructor analyzes that initializer,
  `constructorTextPayloadArguments` names the formal's argument: the payload
  construction neither publishes nor rejects it and records an empty complete
  dependency set. At a call, `textFieldInitializerDependencies` designates the
  argument's owner at the path.
- `textDependentPaths` gives a dependent value's designated paths;
  `textDependentFields` keeps the direct ones. A read of an enum field
  through which a path goes is itself a dependent value, which a `switch`
  observes: `dependentTextPayloadDependency` matches the subject's field prefix
  before the payload. Copying the field out of its value is `GTI-S2045`, and
  so is any relay of a path into a callee.
- `OwnerlessTextField::payload` names a payload requirement. In a
  field-contract scope, a `switch` binding a text payload of a contract
  formal's or the read-only receiver's enum field requires it
  (`contractPayloadBinding`), whether the subject names the field
  (`formal.field`) or calls the formal's accessor for it
  (`formal.accessor()`, or an implicit `accessor()` on the receiver). An
  accessor designates fields (`accessorReceiverFields`) when it is a
  read-only, non-virtual method whose every return is `this.field` or a call
  `this.other()` of another argument-free such accessor; the implicit `field`
  and `other()` count only in a parameterless body that declares nothing. Its
  own returns require nothing (`notePayloadFieldRead`): a caller outside a
  contract scope keeps the result dependent on each returned field
  (`dependentReferenceResult`), and a use of the call on a contract formal
  reads each field (`contractEnumFields`). A `switch` observes a single
  designated field in place; on an accessor designating several it reads
  them all. A text payload bound through any other call whose reference
  result borrows a contract formal (an accessor returning one of several
  fields, say) is a whole use of that formal (`callBorrowedTextFormal`). In a
  generic class, a type-parameter payload
  requires it conditionally. A whole use requires every text payload too
  (`textPayloadFields`), and `contractTextPath` filters open requirements for
  an instance. A relay is decided against each designated path.
- `payloadReferenceRelayArm` recognizes a reference relay of a payload: an
  arm of `switch (this.field)` that is exactly `return binding;` for a
  read-only `auto&` binding. That binding requires nothing.
  `composedTextReference` lets a method that returns a unique zero-argument
  read-only accessor of `this` relay what the accessor relays, and
  `noteReturnedFormalReference` then notes no whole use.
- An overloaded operator records its receiver's and operands' relays like a
  call (`recordTextFieldOperator`). Its `ResolvedOperatorInfo` carries the
  concrete `returnedTextReference`, and a dereference classifies its result as
  a relayed call does (`operatorTextReferenceRelay`).
- A generic class method's type-parameter formal is opaque to its open
  analysis. An instance requires every text field and payload of a
  publishable argument type there, and a call relays and forwards nothing
  into it, so a container cannot store a dependent value.

Publication flows through conversions, constructor field relays and
returns:
- A contextual construction's one expression node is both the argument and
  the converted value. `recordContextualConstruction` notes a dependent
  conversion, `contextualTextValue` classifies the converted value, and
  `storedBorrowDependencies` reads the argument's dependency while
  `contextualTextArgument` names it. `publishTextDependency` does not parent a
  dependency on a local view carrier's own StoredValue loan, so a value over
  a view binding depends on the binding's owner.
- `ConstructorTextInput::sourceField` records a constructor initializer that
  stores a by-value class formal's text field, as `formal.f` or as a
  zero-argument accessor whose sole statement returns `this.f`.
  `relayConstructorTextField` re-roots the argument's dependency at `[f]` to
  the stored path (`BorrowedFieldOrigin::sourceFields = {f}`). The formal must
  be mentioned once and the constructor must keep published text.
- A consuming receiver is a contract receiver (`contractReceiver`). Moving a
  view keeps its source's owner dependence, and
  `ownerlessTextForwardingField` sees through the move.
- `noteDependentTextReturn` records `FunctionInfo::dependentTextReturn` when
  a returned value's single dependency designates the referent of one
  read-only reference formal: an Argument return summary at the text path.
  `publishTextReturnResult` gives each call that summary. Ownerless returns
  are alternatives beside it.
- `notePayloadFieldRead` requires every text payload of a contract formal's
  or receiver's payload-enum field at any read other than the switch subject
  being analyzed (`observedSwitchSubject`). An instance analysis reads its
  receiver at the instance type, so a type-parameter field that is a payload
  enum there is covered. Check copies, borrows and stores for escaping payloads.

Publication nests dependent values in fields and payloads:
- `ConstructorTextInput::wholeValue` records an initializer storing a
  by-value formal of a nested text class (`nestedTextClass`: a publishable
  class with a text path under it) whole in a field or payload of its type,
  and `sourceField` may name a class-typed field of a formal. At a call,
  `relayConstructorTextField` re-roots the argument's one path `P` through the
  stored part `S` to `D + P[|S|..]`, with `sourceFields = P`.
  `publishTextCallResult` nests a dependent class argument that a generic
  function returns whole, as `unexpected` does, and `relayReturnedTextFormal`
  admits such a formal.
- A field read of a nested class, a reference relay to one, and a
  dereference through an operator relay are dependent places with the
  relayed prefix stripped (`nestedTextRelay`). `textReferenceReturnSummary`
  and `payloadReferenceRelayArm` admit references to nested text classes.
  Copying a dependent place other than a named value out is `GTI-S2045`.
- A field contract names a prefix (`contractPrefix`): a text field exactly,
  or a payload-enum field's payload, which covers every path below a nested
  text class payload. A path through a nested class field has no contract,
  so relaying it is `GTI-S2045`. Class payloads holding text take
  requirements wherever text payloads do, and `contractTextPath` keeps them
  in instances.
- A contract formal's reference relay to a nested text class, and field
  chains under it, are noted (`noteContractRelayUse`). A text read under one
  is dynamic and forwards the prefix (`ownerlessTextForwardingField`); any
  use but a field projection requires the prefix when contracts are
  finalized.
- A value initialized from a construction or call that publishes dependent
  text is a new value: it does not continue a moved carrier's loan, and a
  publishing direct initialization re-roots its argument.

A temporary needs no further model. Its construction publishes as above, and
its expression is a dependent value that a field read, a relay or a receiver
consumes, so `fieldSourcedTextResult` classifies a relay of it as it does a
named value's. Only the fresh-temporary receiver mode is extended:
`receiverModeForObject` admits a dependent temporary for a
`receiverTextFieldRelay`, a read-only method whose summary returns one direct
text field of its receiver. That result holds the owner's text and borrows
nothing of the temporary, so `ephemeralBorrowResultSupported` does not apply
to it.

`receiverClassRegionRelay` is the general form for any borrowed state. It
admits a read-only method whose result (a reference, or a carrier holding
borrowed state) is written in one of its class's lifetime regions and whose
summary maps exactly one stored receiver field, or, for a generic member
resolved before its instance maps fields, whose signature names a class binder
the class stores. Such a result is what the receiver stores in that region,
so a fresh temporary receiver may supply it beyond its full expression. The
signature-level region check is shared by fields and methods:
`validateReturnedCallRegion` resolves a returned field or method result of a
carrier parameter to the region the parameter's type supplies for the
written binder. Anything else read from the carrier itself, a value field or
a `this`-region result, lives in the carrier's own storage: the reference's
region for a carrier reference (GTI-S2127 unless it outlives the result),
and, for a by-value parameter, storage that MIR reports escaping.

For checker comparisons, `FrontendOptions::recordProjectedStores` records
direct assignments through mutable reference parameters in free functions.
`mapProjectedStoreRegions` follows each resolved field declaration from its
parameter through the current analysis's region schemes. This distinguishes
siblings even when they have the same erased type. An absent observation or
an unresolved source leaves the mapping unknown. The observations belong to
one semantic snapshot. They neither discharge a lifetime obligation nor
replace the conservative whole-parameter retention contract used by callers.

A function may return a fresh value that holds one of its by-value text
formals in a direct text field. Its `publishedTextFields` lists
each such (formal, field) relay; it is a callee fact, not a return-borrow
summary, so an ownerless call keeps no result borrow.
- `relayReturnedTextFormal` runs at a construction of the function's own
  return type, and at a call of another relaying function. It applies when
  the expression is the function's `contextualReturnValue`, the argument is
  exactly the formal, the class is a publication owner, and the constructor
  stores that formal in one field. Any other use of the formal there is
  checked as a borrow by MIR.
- A generic function decides the relay in its open analysis, which records
  its conditional formal requirements today; an instance re-derives it after
  clearing its contract sets. A call reads the callee's relays from the
  body-analyzed declaration and checks the field against the concrete result
  type with `directTextField`. An open call composes the same way: a
  type-parameter argument at a type-parameter field (`directTextField` with
  `conditional`) relays or requires there and publishes nothing. Otherwise a
  generic wrapper whose callee is analyzed later would declare fewer relays
  than MIR derives for its instance.
- `publishTextCallResult` gives a call whose relayed argument is dynamic the
  constructor's call-site facts: `dependentTextPublication`, `borrowFields`
  and an Argument origin. The result is a `textDependentValueInfo` value, and
  `textDependentFields`, `storedBorrowDependencies` and confinement treat it
  as a publishing construction. A temporary owner or a second owner is
  `GTI-S2045`, as for constructors.
- A callee whose body is in `bodiesInProgress` (recursion) may relay formals
  it has not recorded yet into a text field of its result. When the result has
  one, possibly open, the call is marked `provisionalTextRelays` and
  publishes nothing; its text arguments are checked as borrows by MIR (the
  ownerless requirement the retired text contracts placed on them is gone).
  A result with no such field is an ordinary call. An instance analysis puts
  no body in progress, so a generic instance relays through its own
  recursive call.

A dependent argument or receiver records a `TextDependentRelay` with its
designated fields, while its scope is live. The request's own finalization
consumes it once every body that feeds the relays is analyzed. A callee that
keeps the text is checked by MIR through its store summary; the semantic
`GTI-S2045` for a relay into such a callee is retired. A callee that returns a
reference to text records a relay only as a receiver relay: its
`returnedTextReference` names the receiver's direct text field that each of
its returns designates. `textReferenceReturnSummary` computes it before
bodies, from `predeclaredTextFieldSource` over the returns, in a
field-contract method. A whole switch arm that returns a reference binding of
one text payload (`payloadReferenceRelayArm`) designates that payload when the
switch observes `this.field` directly or through such an accessor, so
`switch (this.slotRef())` relays exactly as `switch (this.slot)` does. At a call, `textReferenceRelay` treats the result as
a read of that field: it is a dependent text place when the receiver
designates the field or is a contract formal, `storedBorrowDependencies`
gives a copy the receiver's owner dependency, and a contract receiver's
relay forwards the field. Any other reference may designate the dependent
field without a loan for the view copied from it, so it takes no relay, and
a contract formal passed to such a callee is not a forward but a whole use. So is a
returned reference that a call borrowed from a contract formal or the
receiver (`noteReturnedFormalReference`): MIR sees that call's loan rooted
at the whole formal. An instance analysis
records no field use, forward or relay. Its finalization leaves relays pending
and skips the contract pass, because looking up the functions a contract names
would record them as functions the instance consulted, and demand their
bodies.

Text a lambda's copy or move capture provided has an owner semantics cannot
name, because a capture is never a lifetime origin (`L-OWN-02`). Its
expression traits stay those of a local value, which is what MIR sees too.
`textValueSources` instead follows a text expression through grouping, the
comma operator, conditional arms, `std::move` and argument or receiver relays
to capture symbols, to calls of a lambda whose `LambdaInfo::capturedTextResult`
is set, and to the local views it reads: by-value text locals and parameters,
never thread-local storage. Each body's `BodyFlowState` records flows between
local views and every escape of checked text: a return, a store into a field,
array element, payload, optional, global or referenced place, a constructor
field initializer, and an argument its callee publishes in a field or requires
ownerless. The tracking is flow-insensitive, as MIR, which sees every write of
a local, is: a local view that is ever given such text holds it for its whole
scope. `finalizeCapturedText` decides the escapes when the body completes. A
function return reports `GTI-S2045` with a captured-text hint; a store is
checked as a borrow by MIR; an argument's call use is
marked as not ownerless; and a lambda return sets the lambda's
`capturedTextResult`, which makes each call of
it captured text again. Forming a GTI invocation pointer from such a lambda is
`GTI-S2045` too: the erased invocation has no result-origin contract that
could carry the text to its callers.

A closure over a dynamic view keeps that view's loan, as a copy of the view
would. `capturedTextLoans` names the loans an expression's value carries: a
lambda expression's copy and move captures of a view with a retained loan,
and through a lambda call whose result is captured text, a relaying call, a
conditional or a local, what its closure carries. `recordCapturedTextCarriers`
makes each such local binding, and each binding that borrows such a carrier
(a reference or callable view of the closure), a loan-flow carrier of those
loans in `LoanFlowState::capturedTextCarriers`. These carriers have no
retained-loan binding of their own: each use extends the view's loan, a
carrier in a nested region keeps it to the region's end, and the loan ends
after the last use, so a later change, move or replacement of the owner is
`GTI-S2017` exactly where it would be for a copy of the view. HIR and MIR keep
the view's own loan with that endpoint, and MIR's loan flow checks the owner's
later accesses against it. Assigning such text into an existing binding is
`GTI-S2045`, as assigning a dynamic view is. A closure copied into owning
erased storage does not carry the loans yet.

For a bounded exclusive reborrow, semantics records a distinct child loan and
its mutable parent. The accepted source place has one stable symbol or receiver
root and named-field, fixed-array index, or checked-dereference projections.
Prefix-overlap of those projection paths is a conflict; divergent paths remain
conservative unless both sides name known, different fields or constant
in-range array indices. A whole root therefore conflicts with its descendants
while sibling fields and exact sibling elements can remain independent. A
mutable parent is suspended while any mutable or read-only child is active and
fully reactivates only after its final active child reaches a frontend-selected
endpoint. Known-disjoint children may coexist, and direct access through a
disjoint parent projection remains valid. The same relation composes into
nested chains; read-only-to-mutable upgrades are rejected. Dynamic indexed,
raw, and opaque sources do not receive precise conflict treatment in this
slice.

Reference-return escape checking follows ordinary reference aliases through
`BindingDependency::parent`, as it already follows accessor transients and stored
reference dependencies. A local reference slot is not an owner of its referent.
The ancestry must reach an entry loan or receiver storage; local physical
storage and cleanup-bound ancestors remain invalid. The separate return-origin
check still proves the exact selected owner, projection and access permission.
This general rule also covers restored-reference locals, replacing their former
special-case escape exemption. HIR/MIR retain the existing loan graph and return
metadata; no runtime lifetime state, allocation or backend inference is added.

Semantics chooses all proven endpoints and reports invalidation conflicts. HIR
and MIR preserve those choices; they do not recompute liveness from emitted
C++ references.

A checked ordinary call or constructor can publish a sole-origin,
lifecycle-bound stored value with mutable exclusion even when its selected
input is a shared stored reference. The input's abstract entry loan supplies
the address and lifetime; it remains read-only. The result receives a distinct
mutable child at the exact external projection, without claiming that the
referent occupies the carrier's physical storage. This bounded publication
requires the checked result summary and an unconditional single dependency;
it does not permit ordinary read-only reference upgrades. While the result is
live, overlapping ancestor reads and second publications report `GTI-S2017`.
Disjoint stored projections remain independent, and destruction of the result
ends its exclusion even if the result was never read.

An unretained global-origin call loan is a temporary and receives the ordinary
full-expression endpoint. Retaining a mutable result creates a symbol-rooted
lexical loan that is deliberately not shortened by local last-use planning;
this makes two aliases from repeated singleton accessors conflict until an
explicit nested scope ends the first. The concurrent profile rejects the
underlying mutable global/static binding before this single-threaded loan rule
can authorize unsynchronized process-wide mutation.

## Defined Integer Arithmetic

The public `<std/numeric>` wrapping, saturating, and checked-result functions
are ordinary, exact scalar overloads. Each delegates to one compiler-trusted
prelude operation selected by declaration identity, never by a user function's
spelling. Semantic analysis requires two operands of the same concrete
fixed-width integer type and records the selected operation and mode in
`ResolvedCallInfo`. Wrapping and saturation return that integer type;
`checked_add/sub/mul` return the declared
`expected<T, std::arithmetic_errc>`.

The scalar constant evaluator dispatches those nine identities to the compiled
checked-integer engine. Private `llvm::APInt` computation implements the
mathematical boundary, while `ConstantInteger`, the checked-result record, and
their GTI-owned domain remain semantic representations. Wrapping, saturation,
and checked-result state therefore agree at compile time without exposing LLVM
types or inheriting host integer overflow. Ordinary operators retain their
distinct checked-failure meaning.

## Defined-Failure Meaning

Under [Execution §4.10](../language/execution.md#410-defined-runtime-failure),
semantics owns the bounded local category/detail set of each resolved checked
detector and whether a call-like operation may propagate an existing failure.
Only a language-required constant context or an existing direct-literal rule
may instead issue a frontend diagnostic. Optimizer proof that an ordinary
well-formed expression will fail does not make it ill-formed; its runtime
failure remains observable. HIR binds remaining outcomes to concrete source
anchors and MIR chooses executable failure/cleanup edges. A propagating
call preserves the original record byte-for-byte and does not acquire or select
the callee's possible origin categories. Neither later phase nor the backend
may infer a category from operator spelling or a native helper.

The first semantic identity slice is implemented in `gti/failure.h` and
`SemanticModel::findDefinedFailure`. It gives checked integer arithmetic,
numeric conversion, fixed-array and string-view indexing, unique-owner access,
expected observers, private storage operations, allocation, ordinary GTI
calls, concrete construction, resolved operators, and confined callables one
compiler-owned vocabulary. An expression may retain more than one distinct
origin; outcomes within each origin are sorted and deduplicated. Propagation is
recorded independently for direct, virtual, constructor, and callable edges,
without copying a callee category set or changing the origin anchor. Exact
`nullptr_t` contextual construction is reclassified after constructor
selection so the late contextual step cannot lose its constructor channel.

The failure-metadata builder interns exact frontend origin records into
artifact-local sites, including the two hosted-plan operations below. The
generated hosted startup invokes the source-graph initialization plan through
the merged verified `Module/0` body inside the hosted containment boundary; a
no-entry artifact uses the separately verified initialization guard. Hosted
containment, same-thread callback firewalls, managed-task handoff/re-raise,
and double-cleanup-failure records are implemented for their admitted families.
Remaining trusted host origins, broader function-effect refinement, embedding
activation and foreign-thread callback containment require their own evidence;
generated integrity helpers are not a second source-body authority.

For an owned-argument entry, `HostedProgramEntryPlan` records the exact source
entry, canonical vector/string constructors, append target, source unit, and
`main` anchor. It owns exactly the two adapter-local operations that no source
expression spells:
`hosted_runtime_contract_failure/negative_argument_count` and
`numeric_conversion_out_of_range/hosted_argument_count`. Allocation detectors
remain on the exact vector constructor, string constructor, and append callee
records; the adapter does not re-site them. The stable
`allocation_failure/hosted_arguments` detail is reserved but currently has no
producer. HIR copies this plan as data. A backend may not rediscover any target,
origin, or anchor. `MirLowerer::lowerHostedStartup` builds the executable
hosted-startup body from that retained plan; this is an implemented verified
MIR schedule, not a future backend-to-MIR cutover.

Program storage is never destroyed. An initialization step records with
`requiresActiveCleanup` whether its type has something to clean up; no later
stage plans that cleanup. `GTI-S2061` refuses such a type for `constexpr`
program storage and for function-local `static` constants, and names the first
declared cleanup, base or field as the cause. For any other root
`effectiveDestructor` looks for a destructor that does more than release memory,
through arrays, captures, payloads, bases, fields and what an owner holds, and
`GTI-S2143` warns that it never runs. A class declares
`[[releases_memory_only]]` to say that its own destructor has no other effect;
the walk then continues with its type arguments. The dynamic type behind an
owner of a polymorphic class isn't known, so that warning says "may".

## Bounded Aggregate Constant Evaluation

Semantics owns eligibility and results of the `L-CONST-01` bounded constant
queries; the staged verified-MIR profile owns execution for its admitted
bodies. Recursive constant nodes retain exact scoped-enum, array, class, generic type, and value-
argument identity; declaration spelling and emitted C++ types are never used as
substitutes for those identities. One execution context carries concrete
generic substitutions, automatic values, and an optional read-only receiver
through constexpr calls and constructors while enforcing the request's
configured step and call-depth limits (`CompileLimits`).

Staged lowering brings the checked data of referenced constexpr program
storage and its address dependencies into the ordinary initialization plan.
A borrowed result must pass MIR's static-result proof and the executor's
publication check. The persisted address records the storage symbol and
typed field or fixed-array projections. Each request reconstructs read-only
designators from those symbols, with
one storage cell per symbol under the ordinary constant-storage budget.
Verified MIR checks symbol, path, access and type before LLVM emits the
corresponding relocatable addresses using the selected target layout.

Staged class discovery distinguishes generic type-argument identity from an
executed object layout. A metadata carrier or ordinary user-defined type tag
may name a polymorphic, inherited or otherwise runtime-only class without
constructing it. Such arguments preserve exact enum identities but do not
eagerly enqueue class layouts. Actual fields, parameters, results and executed
construction discover their required layouts normally and retain the constant
profile's restrictions. This is a general identity/representation distinction,
not an exemption for named reflection types.

Only fully initialized structural aggregates enter this representation.
Bases, polymorphism, union state, active cleanup, and unsupported field types
remain outside the published aggregate profile. Read-only address fields
retain their verified static referents. Local constexpr execution can also
use mutable receivers and transient references under ordinary MIR checks.

Literal-backed text inspection dispatches on resolved `StringViewSize` and
`StringViewEmpty` intrinsic identities and the typed string-view index
operation. Its byte/length kernels live in `constant_evaluator`, independent of
AST or library spelling; indexing preserves unsigned code units and rejects
negative and end-or-later offsets, matching the verified-MIR runtime operation.
The semantic interpreter supplies operands and consumes source-located failures.
Read-only operator expressions normalize their already-resolved receiver and
arguments into the same constant-call boundary as named methods. This shares
generic substitution, argument observation, and completed-definition checks;
operator bodies require staged MIR and never fall back to AST execution.
Within MIR, an exact static read-only nominal call operator uses the ordinary
function target and receiver. Recorded read and non-consuming mutable
capabilities are admitted; consuming invocation, lambda execution and raw
operations remain excluded. This does not add a second overload resolver or
special stdlib path.
Completed constexpr free-function closures, including concrete type/value
generic calls, now execute through
staged ordinary HIR, exact failure metadata, and verified unoptimized MIR before
whole-program analysis completes. `semantic_constexpr.cpp` owns this bridge;
the frontend lends it the request's source graph and source manager so failure
metadata uses real source bytes, not synthesized locations. All staged
identities die with that synchronous request. Definition availability is
recorded after body and scope analysis, not at declaration registration.
For a fully selected body this includes loan-flow validation. A generic primary
with deferred branches is only available for concrete reanalysis: its
availability is not an executable flow proof.

A value- or type-dependent `if constexpr` in a symbolic primary now records an
explicit deferred selection. Neither arm contributes primary semantics. The
body-local flow state records that its CFG is incomplete; name/type checking and
independent assertions continue, but missing-return, move availability,
receiver-restoration and loan-endpoint proofs cannot use that incomplete CFG.
Concrete analysis selects the arm and reruns all those checks with fresh body
state. HIR rejects any still-unselected branch rather than emitting an empty
branch. Unused-mut advice is withheld for a deferred-flow body's locals since
uninspected arms may contain writes.

Required constants encountered during concrete reanalysis of any instance kind
(function, constructor, destructor, or class field initializers and static
assertions) stage against its canonical base model, never its partially
analyzed delta. Nested workers keep separate semantic state and share only a
constant-request work account and the list of instances whose reanalysis is
open along the staging chain. Nested staging counts toward the depth bound,
and its executed work consumes the same step budget as the enclosing
request. Recursive semantic-staging cycles therefore fail with a resource
diagnostic instead of unbounded reentry. An assertion's constant may need the
instance that owns it, as when a class assertion or a destructor reflects on
the class's fields. A worker then reanalyzes that open instance without
evaluating its assertions: the enclosing reanalysis owns their outcome, and an
assertion yields no value. Other required constants, such as `if constexpr`
conditions, are still evaluated, so a genuine cycle still fails as above.

Concrete reanalysis resets body scopes, so early HIR discovery uses a lazy,
isolated semantic provider rather than reentering the unfinished caller. Its
request-local worker copies the sealed catalog and flow state, preserves
declaration IDs, and shares the sealed callable registry. During synchronous
instance analysis the worker reads the suspended caller's canonical semantic
model and writes to its own delta. The reads belong to the constant, not to the
caller, so an active demand sink of that model is paused for the worker, and the
returned delta passes over it when HIR looks functions up through the delta.
Only a model with a base or a reuse journal, which has further marks, gives the
worker a private snapshot (`SemanticModel::onlyDemandObservesReads`). An
immediate expression is staged the same way: its synthesized entry function is
lent to the readers of the caller's model for the lowering and never recorded.
`constexprStagedModelCopies` counts the snapshots; a constant required by an
ordinary body needs none. Ordinary instance analysis
produces each typed delta. The requesting analysis validates each returned delta against any
retained invalid effect query before staged HIR can execute it. The adapter uses
non-owning argument views and materializes a lookup key only when such failures
exist; this does not copy the caller's mutable effect graph into the worker.
Non-generic closures do not allocate this worker. Instance deltas expire after
the synchronous lowering operation. The worker retains its catalog and flow
state while the declaration order, whether a concrete reanalysis is open, and
the available constexpr definitions and constructors are unchanged. Its
borrow of the current model ends when the instance analysis returns. HIR
consumes its deltas before the caller resumes. A batch call journal stays on
the caller's model. Tests retain enclosing locals and
live loans across this boundary.
Concrete semantic diagnostics are authoritative and cannot fall back to legacy
execution.

A staged evaluation is a pure function of its target (function, or the exact
resolved construction), substitution, argument and receiver constants, and of
its environment: whether a concrete reanalysis is open, the constexpr
definitions and constructors its worker may execute (those declared before the
current point) and those HIR may lower. One request therefore records each
successful evaluation once (`StagedConstantResults`, shared like the work
budget by the primary analysis, its reanalyses and every worker they stage
through) and replays it wherever all of those match. A replay charges the steps
the evaluation consumed and reports its warnings again, and is used only where
the evaluation's limits still hold: the current steps plus that charge stay
within the request's step limit, and the current staging plus call depth is no
deeper than the one it succeeded at. Otherwise, and for every failure, the call
executes as before, so exhaustion and failure diagnostics are unchanged.
Results holding an executor-local transient owner are never recorded, and
neither is a call made while the outer authority retains an invalid effect
query. Requirement policies written with reflection repeat a few such calls
across every instance that checks them; on the ordered-query fixtures this
removes over 95% of staged executions. The record dies with the request,
including in an editor snapshot that adopts a preamble.

Unsupported closures/profile operations still use the existing AST driver;
work already executed consumes the shared limit, and arithmetic/resource
failures are authoritative. Direct semantic-only callers without source text
also retain the early kernel. Fixed arrays and passive structural record
parameters, local copies, indexed/field mutation, and returned values now use
ordinary MIR places. Class catalogs retain exact concrete field identities;
runtime destruction or borrowed fields cannot be hidden behind passive
constant storage. Completed explicitly constexpr constructors with explicit
field initialization and read-only constexpr methods now execute in that same
profile, retaining exact receiver identity and constructor failure provenance.
Direct constructor and read-only/static method roots use the same request-local
staging service, including exact generic owner substitutions. Declaration-default
schedules and returned-view loans remain staging/profile work. The bridge
does not introduce a new executable representation or weaken whole-program
publication seals. Request metrics count actual completed MIR evaluations so
tests can distinguish this path from compatibility fallback.

`convertConstantToType` is shared by both execution mechanisms in the constant
service. It preserves exact aggregate/enum identity, checked numeric domains,
binary-float formats, and the char/uint8 code-unit conversions. Neither engine
may introduce a separate cast policy.

Constexpr declaration validation checks potential type eligibility before
instantiation. Concrete reanalysis retains signature-shape and ordinary
ownership checks but does not reject a generic runtime-only type substitution
merely because the declaration is constexpr. Required constant execution still
checks exact types and operations independently. Contextually signed integer
literals retain their whole checked mathematical value, avoiding a fictitious
positive intermediate outside the target domain. MIR execution shares the
exact single-use signed-minimum literal query with native emission; ordinary
negation and its overflow behaviour are not relaxed.

Read-only and mutable reference signatures are potentially constexpr-capable when the
referent is supported. Ordinary binding dependencies and return-origin checks retain
authority; the staged MIR evaluator alone executes reference calls and produces
the observed referent value, not a persistent reference constant. Failed staging
does not fall back to an AST interpretation of newly admitted reference rules.
Mutable and non-consuming receiver methods/operators and `void` helpers use
that same boundary. Constant execution retains mutable referent origins across
selected calls; semantic access, loan endpoints and return-origin rules are
unchanged. Constructor-body edits require the canonical explicit field-write
schedule. Unsupported executed operations in a mutation-capable staged closure
are authoritative failures, not an invitation to retry a value-copy AST
interpretation. The failure is mapped back through HIR to the executing source
expression, including helpers in another unit. A failure on a block terminator
with no source of its own, such as step exhaustion on a loop's back edge, maps
to the last located instruction of that block, else to the condition of the
statement the jump continues to. A call-depth failure on entry to a body ran
none of it and keeps the requesting site, with the entering calls as notes.
An AST compatibility caller cannot independently stage a mutable callee: its
snapshots do not retain writable origins. The enclosing body must run as MIR.
Existing reflection expansion
and metadata resolution precede this service and are not reimplemented here.
Constructor reference parameters preserve those same origins. Selected
declaration defaults, explicit nested source constructions and generated default
constructors now stage their canonical field initialization schedules. Stored
references and initialization targets without that explicit MIR schedule remain
outside constant execution.

A counted text constant shares immutable bytes across MIR operand loads,
projections and calls. Indexing reads a single unsigned byte. Constant equality,
hashes, literal publication and staged cache keys still use the counted bytes,
including embedded NULs. Narrowing checks the bounds relative to the current
view and changes only that view's range. It traverses no bytes, so it incurs
the ordinary instruction charge without a bulk copy charge. Staged memory
accounting includes the retained backing even for a short slice.

The private constant storage operations for text construct a checked slice
of a counted view in vacant character slots and destroy a live character
prefix in reverse order. Both require the exact writable pointer and object
lifetime permission in verified MIR. Each charges the complete count before
traversal and checks every slot against the request's typed allocation,
bounds, epoch and liveness. Characters have no destructor. Other element
types still drain through the ordinary source cleanup loop. Native code folds
the constant-evaluation query to false and traps on any unguarded use of
these evaluator-only operations.

Ordinary scoped enums use the canonical MIR integral-enum catalog and
`EnumConstant` operation. The executor reconstructs a nominal `ConstantEnum`
with the semantic underlying domain, validates external constant arguments
against that domain, and compares enum switch labels through the shared
constant comparison kernel. No native enum representation or public library
name supplies authority. These passive values use the same checked locations,
aggregate copies, constructor/method calls and shared budgets as scalar
builders. Payload-enum execution remains a separate
profile; it is not admitted by the integral-enum catalog.

## Boundaries

- Resolve names, types, visibility, overloads, access, conversions, ownership,
  and dispatch here—not in HIR, MIR, C++ emission, or the LSP.
- Publish declarations through source-unit visibility maps; the combined AST
  does not imply global visibility.
- Keep constant evaluation backend-neutral in `constant_evaluator.h` and record
  results in semantics before lowering.
- Bind compiler-private intrinsics and native linkage by trusted declaration
  identity. Call-site spelling must not grant behavior.
- Preserve the selected function/class/constructor IDs and source provenance in
  every downstream representation.

Language rules belong in [`docs/language/`](../language/index.md); this document
only describes their implementation ownership.

### Embedded byte storage

The frontend creates an immutable, source-local `constexpr uint8_t[N]`
declaration for each distinct embedded input in a unit. The declaration's
packed constant retains the exact array type and byte extent with no
per-element syntax or constant nodes. Semantics rewrites the public
expression into the normal checked array-to-span call. The program
initialization plan records the backing array as data-only. Staged MIR
materializes that verified static origin and can project individual bytes
with the same checked array rules. LLVM emits the packed array as constant
data. Both paths use the ordinary source-defined span code.

When an otherwise publishable constant expression consumes a borrowed
intermediate, staging keeps the producer and consumer in one verified MIR
body. Its temporary loans live until the full expression completes, and only
the final persistent value returns to semantic analysis.

## Staged Constant Limits And Reuse

Every constant request owns one `ConstexprWorkBudget`: the step count, the
staging depth, the chain of staged evaluations being lowered and, after a
failure, the exhausted limit with the function that was executing. The chain is
bounded by the fixed `stagedNestingLimit` (64), separately from the configured
call depth, because staging retains a separate analyzer, catalog and HIR
preparation state at each level. A target already on the chain is reported as
a recursive or cyclic staged definition. Concrete reanalysis workers, nested staged evaluations and the
compatibility interpreter charge the same budget against the compilation's
`CompileLimits` (`FrontendOptions::limits`), which every worker analyzer
receives at construction. The MIR evaluator receives the remaining budget as
`MirConstantLimits` and reports which configurable limit it exhausted; the
request's diagnostic names that limit, its value, the executing function and
the flag and manifest key (see
[implementation limits](../language/static-semantics.md#3112-implementation-limits)).

`StagedConstantResults` is shared by every analyzer of one analysis request and
reset with it, so no reuse crosses a compilation or editor snapshot. It keys a
staged evaluation by callee identity, generic substitution, constant arguments
and receiver, and its environment: whether a concrete reanalysis is open and the
constexpr definitions and constructors the worker may execute and HIR may lower.
A successful value or void completion is replayed; the lowered call closure
(verified MIR and diagnostic locations, keyed without arguments and receiver) is executed again with
new arguments instead of being lowered again, unless a pending constexpr callee
it holds as a declaration has since been completed. A replay charges the steps the
original evaluation, or the original lowering's nested work, consumed and
replays its warnings, and is used only where those steps fit the remaining
budget and the original staging depth is at least the current one; otherwise
the request runs fresh and fails exactly as it would have. Failures and work
done while a layout query exhausted its budget are never recorded.
`FrontendOptions::reuseConstantEvaluations` disables both caches for tests that
prove a program's diagnostics are identical either way. The closure keeps
the synthetic statement owners (including generated consuming ranges),
expression pointers indexed by HIR value ID
and condition and value IDs for statements in source functions, constructors
and destructors. This preserves diagnostic lookup order after the request
releases the full HIR. Resource-limit diagnostics obtain the callee and owner
from the corresponding verified MIR instances.

Pending and published closures share a request-local limit of 256 entries.
The ordinary budget is 256 MiB of estimated retained IR. To avoid repeated
lowering when large implementations alternate, one published implementation
that has already been reused can contribute up to 128 MiB of its own size
outside that budget. The combined limit is 384 MiB. Eviction recalculates
the allowance from the remaining entries. Pending writes always fit within
the ordinary budget and reserve their share until commit or discard.
Eviction considers preparation cost per estimated byte and reuse frequency
and recency. A closure larger than 256 MiB still executes for its caller.

Procedural macros can reuse portable expansions for identical written
arguments. Across project builds this requires a fixed imported definition and dependency graph, the same
limits, matching tokens and relative positions, and a top-level invocation.
The result contains syntax and resource costs. The frontend parses it,
relocates spans, assigns current hygiene contexts, charges the original work
and checks the expression in the current scope. A change to a local binding
can therefore produce a new diagnostic even when the expansion is reused.

In an incremental project build, a successful, warning-free imported
constant invocation can also supply a value across processes. The caller
checks the selected declaration and the exact inputs again. The key includes
the sets of functions and constructors visible to the evaluation worker.
An unrelated local declaration can shift statement numbers while leaving
those sets unchanged. Class, enum and
field identities in structural constants must resolve to their original
locations in fixed dependencies. A hit charges the recorded work only when
the remaining step and depth budgets suffice, and propagates any requirement
for native layout. Rejected queries use the ordinary evaluation and diagnostic
path. A result enters the table only when the enclosing attempt commits.

Staged MIR lowering uses the same callee-first order as runtime code.
Only recursive groups iterate to refine failure effects. The closure owns the immutable program after
full borrow, cleanup and whole-program verification. Each subsequent constant
or procedural invocation runs against that same program with its own arguments
and remaining resource budget. Passing raw MIR to the evaluator still requires
whole-program verification.

## Immediate Invocation Publication

`consteval` shares constexpr signature eligibility but requires ordinary
invocations to execute during semantic analysis. Selection precedes enforcement:
free/member/operator calls, constructor expressions, implicit declaration
construction and conversion operators, and contextual boolean conversions use
the selected declaration identity. Immediate bodies defer their inner calls to
their enclosing MIR execution frame. Dependent requests are checked in concrete
semantic reanalysis, with the same declaration availability and resource limits.
Argument values can carry that dependency even when the selected parameter
types are concrete, as in a layout query on a type parameter or an unresolved
value parameter. Independent runtime arguments remain invalid in a generic body.

`SemanticModel::ImmediateInvocationInfo` retains the proved result and its exact
expression information separately from the source operand's type and constant.
This matters for an implicit conversion: the operand and converted value have
different semantic types. Semantic snapshots own the records; instance deltas
fall back to their base. Staged requests disable incidental expression-constant
writes and require MIR execution, preserving the existing constexpr behavior
and preventing a compatibility AST fallback for immediate requests.

HIR publishes only the result, before traversing the original call operands or
conversion schedule. MIR's constant-substitution inventory retains the exact
value; body and program verification prove its typed publication. LLVM uses its
existing target layout constant materializer. No public library name controls
admission, and no runtime immediate call recreates the result.

Explicit character conversion of a non-`uint8_t` integer also uses this
immediate publication boundary. Semantics requires a constant operand in
`0..255`, with MIR-required constexpr calls and the existing request limits;
open value-dependent requests defer to concrete reanalysis. The result is a
character constant, so runtime lowering neither repeats operand execution nor
introduces a new numeric-to-character instruction. The source operand retains
its integer type. Runtime `uint8_t` conversions keep the existing code-unit
bridge, and aliases cannot bypass either rule.

A direct `consteval void` expression statement uses the same verified MIR
executor and shared resource budget. Semantics records successful completion
against the statement, selected function identity, and analysis snapshot. HIR
retains a statement-bound completion inventory without lowering a call or
full-expression value; verification compares it to the semantic proof and
rejects an unproved empty expression statement. This profile is limited to a
call that is itself the statement's root expression.

For an empty `return;`, semantics first selects the implicit constructor using
the ordinary return rules. If it is immediate, the selected constructor and
its defaults execute through staged MIR at that return. The return proof owns
the exact passive constant; dependent selections defer to concrete generic
reanalysis. HIR publishes a source-less literal with the existing constant
substitution marker and return full-expression identity. The verifier checks
the statement proof, selected constructor, constant, class traits, and absence
of a runtime constructor schedule before MIR lowering.

## Persistent declaration identity foundation

`persistent_declaration.h` supplies compiler-owned, versioned function keys for
library metadata. Keys alone are not an importer or a callable interface; the
scalar importer below adds the necessary contract and linkage checks. The initial structural profile admits nongeneric namespace-level GTI
functions whose parameters are canonical fixed scalar types. Class members,
generic/pack/constrained declarations, native linkage, compiler-private or
intrinsic declarations and macros reject. Borrowed, nominal, aggregate, native-C
scalar distinctions and other unsupported parameter types reject rather than
being flattened to a spelling. No language or normal build behavior changes.

The driver supplies logical package, target and module identities. Source-local
functions additionally require a relative logical source-unit key; ordinary
module declarations forbid it. Neither physical paths, source hashes, AST
addresses nor numeric session IDs enter the key. The qualified declaration name
and ordered canonical parameter types distinguish overloads. Return types,
defaults, contracts and bodies are deliberately not overload identity: the future
interface record must check their compatibility separately before allowing calls.
Visibility and compiler trust cannot be inferred from a key.

The canonical grammar begins `gti.function-key.1:` followed by decimal-byte-length
and colon framed fields: package, target, module, logical unit (empty for module
scope), qualified name, scope (`local` or `module`), decimal parameter count, then
one explicit wire type spelling per parameter. Lengths/counts have no leading
zeroes. Scalar spellings are i8/i16/i32/i64, u8/u16/u32/u64, f32/f64, bool and char;
void is not a parameter. Tags map directly to existing `SemanticType` values,
not a new type domain or numeric enum serialization. A decoded record must
re-encode byte-for-byte; trailing bytes, unknown profiles/tags and truncation
reject. Limits are 16 KiB per key, 1024 bytes per field and 256 parameters.
Controls and unsafe logical source components reject. Keys perform no filesystem
access and confer no package provenance or trust.

`persistent_declaration_identity` checks semantic projection, ordering/relocation,
overload and owner separation, strict profile rejection and malformed bytes.
`persistent_declaration_process` compares independent frontend processes. These
keys now identify exports in the bounded `.gtilib` interface described below. The rest of
F1 remains in the build plan.


### Concrete instance identities

[RFC 0016](https://github.com/lang-gti-official/rfcs/pull/17) adds a separate
compiler-private identity table for the checked HIR snapshot. The scalar
metadata grammar above remains unchanged. Lowering indexes the table by local
handles and seals it with the rest of the program. Only the digest enters a
private native name. No digest can authorize reuse of a checked body.

The versioned recipe frames each component by byte length and uses BLAKE3.
A named module uses its registered package and logical module name. The
package entry path identifies an unnamed application target. Library modules
share the library domain across producer and consumer. Source-local names add
the relative unit. Standard library units use their logical import names and
direct compilation uses the entry filename and relative sources. Moving the
checkout changes none of these components.

Function identity includes the qualified name, receiver, operator, generic
parameter shape, declaration parameter patterns and concrete arguments.
Generic binders use class or callable positions. Type recipes preserve nominal
owners, native scalar kinds, reference and pointer access, array lengths,
function signatures, concrete packs, value arguments and closure contexts.
Constructors and destructors refer to their concrete class. Lambda ordinals
are local to the creating instance in source order. Positions, body text and
ordinary result types do not identify overloads. A conversion operator also
needs its destination type. Missing owners, open concrete types, cycles,
ambiguous matches and over-budget recipes yield no persistent key. Interface,
effect, lifetime, layout and body equivalence remain separate obligations.

### Nominal references across semantic snapshots

`PersistentTypeRegistry` explicitly binds compiler-owned class/enum records to
logical package/target/module/name keys. Class and enum domains remain distinct,
even when their numeric IDs and names coincide. The registry rejects zero IDs,
conflicting key-to-ID or ID-to-key bindings, unsupported owner/substitution
profiles and compiler-private identities. Repeating the same binding is harmless;
failed bindings preserve prior entries. Each snapshot builds its own registry,
so decoding a reference selects that snapshot's declaration ID. An absent key is
an error, never an invented declaration. The registry is capped at 4096 bindings.

Nominal keys use `gti.nominal-key.2:` and the existing canonical length-framed
fields: kind (`class` or `enum`), package, target, module, qualified name, and ordered generic parameter shape. Shape characters
are `t` (type), `v` (uint64 value), and `p` (final type pack); empty denotes a
nongeneric declaration. They contain no layout or member records. Primary class
and enum generics are admitted. Transformed class families, exact specializations,
nested-class owners, projected binders and compiler capability types reject
rather than collapsing to their primary name. Value packs and nonfinal type
packs reject. This bounded profile
must grow with explicit enclosing-owner/substitution records, not heuristics over
qualified spellings. Logical ownership remains caller supplied; keys confer no
visibility, capability trust or artifact compatibility.

`writePersistentType`/`readPersistentType` map a bounded recipe directly between
existing `SemanticType` values. `gti.type.2:` is followed by length-framed explicit
scalar tags, or `nominal` plus a nominal key, a decimal type-argument count and those recursive
recipes, then a decimal value-argument count and canonical decimal uint64 values;
or a structural tag followed by its child recipe. Structural tags are `ref`, `mut-ref`, `ptr`, `mut-ptr`, and `array`;
arrays also carry a canonical decimal uint64 extent before their element recipe.
Access mode, extent, nominal identity and substitutions therefore survive
remapping. Complete argument vectors are required: defaults are resolved before
serialization. The registry checks fixed type/value arity and permits expanded
arguments only for a final type pack, including an empty pack. Symbolic values,
unexpanded packs, unknown/dependent type arguments and noncanonical value payloads
reject. Binder names, numeric generic IDs, defaults and constraints do not enter
identity; defaults and constraints remain mandatory future interface facts. Unknown
or extraneous semantic payloads, unresolved nominal references, noncanonical bytes,
truncation and trailing data reject. The existing scalar-only function-key version
is unchanged; this type recipe is a prerequisite for richer function interfaces.

The codec bounds encoded bytes to 16 KiB, depth to 32 and visited type/value nodes
to 256; each declaration/argument vector is also limited to 256; ordinary fields retain the 1024-byte bound, with a complete nominal-key field
allowed up to the enclosing byte limit. Caller-owned trees are preflighted before shape comparisons or copies.
Decoding re-encodes canonically before returning. Version 1 nominal/type recipes
are deliberately rejected: these development formats are not shipped import
interfaces. The version 1 scalar function-key grammar is unchanged. It validates representation shape, not whether every structural type
combination is permitted in a source declaration. The eventual importer must
perform semantic eligibility and complete contract/layout verification before
publishing a declaration. Borrowed type references alone are not borrow summaries.
This adds no AST/HIR/MIR parallel type system and no normal compilation path.


### Imported typed declarations

The compiler projects compiled interfaces into exported declarations on a
virtual source unit. The driver marks the unit with `compiledScalarInterface`.
The name survives from the [earlier scalar profile](archive/engineering-history.md#scalar-imports).
Source syntax cannot mint that provenance or gain compiler-private access.

For a bodyless function on that unit, definition closure checks the exported,
safe, non-member signature. It excludes generic parameters, packs, defaults,
constexpr functions and private capabilities. Despite their historical names,
`isCompiledScalarValueType` and `isCompiledScalarResultType` also admit concrete
class and enum identities and a single reference layer with read-only or
mutable access. Only results can be `void`. Type eligibility alone cannot
establish a valid import. The [typed driver profile](build-and-driver.md#executable-typed-separate-compilation-profile)
describes metadata, borrowing, eligibility, compatibility and dependency checks.

Ordinary unresolved calls still require a definition. Imported calls retain
conservative failure handling. The compiler verifies bindings before LLVM
emission. A manifest selects exported overloads from the root module and
supplies package and target identity. It cannot publish private declarations
or turn an imported unit's declarations into local exports.
See [ADR 032](../decisions/032-compiled-library-bundles.md) for design rationale.

### Implicit call argument construction

Ordinary call resolution completes its exact and temporary-reference pass before
probing one-step implicit construction. The final pass skips inference through
a mismatched converting class parameter (including a read-only reference), resolves
other arguments, and selects one function and constructor without conversion
ranking. Semantics records contextual construction on the original argument,
which retains its source type and identity. Runtime constructions use the same
synthetic HIR direct initializer, selected constructor, argument stages, effects
and MIR cleanup as declaration construction. Consteval constructors retain the
existing immediate constant publication path. Operator resolution does not opt
into this tier.

A converted reference argument must pass the existing temporary read-borrow
assessment and the selected function's escape contract. Its index is published
in `ephemeralBorrowArguments`; lowering materializes and borrows the constructed
value, never the original operand. Complete stored-field dependencies accompany
borrow-carrying contextual constructions, including unconditional region carriers.
No protocol-side conversion decision or temporary lifetime extension is added.
A published immediate class constant is also a materialized temporary: MIR's
literal verifier checks its exact constant and type, while the ordinary
call-input loan and drop proofs govern a read-only borrow of that value.

`ResolvedCallInfo::checkedArguments` retains the selected construction and argument
index for hover. The original occurrence remains the source identifier; adding
validation must not change rename, reference or semantic-token identity.

Immediate requests run under the request's configured step and call-depth
limits (`CompileLimits`), like every other constant context. Nested execution
inherits one budget. The existing request-local `StagedConstantResults` cache reuses completed
exact requests while charging their original work. A terminal panic
fails the request as `Panicked` with its constant text, the same compile-time
panic rule as every other constant context; the immediate diagnostic owns
caller blame and trace presentation. This reuses canonical verified MIR and
never retries an immediate request through the compatibility AST interpreter.
